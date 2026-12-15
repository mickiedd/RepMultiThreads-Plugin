// Copyright 2026 Mickie Zhou. All Rights Reserved.

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "TsRepReliableRpcReceiver.h"
#include "Async/ParallelFor.h"
#include "Async/Async.h"
#include "HAL/PlatformProcess.h"
#include "SocketSubsystem.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTLS.h"
#include "Misc/ScopeExit.h"
#include "TsRepClientWire.h"
#include "TsRepClientReceiveDrainPolicy.h"
#include "TsRepClientStartupPolicy.h"
#include "TsRepPlayerIdentity.h"
#include "Structs/ServerSideStructs.h"
#include "TsRepThread.h"
#include "TsRepClientReconnectFailure.h"
#include "TsRep.h"
#include "TsRepSocket.h"
#include "TsRepRouter.h"
#include "TsRepIPv6Diagnostics.h"
#include "TsRepProtocal.h"
#include "TsRepRPCArchive.h"
#include "GameNetConnection.h"
#include "UObject/StrongObjectPtr.h"

namespace TsRepClientWireTests
{
	static constexpr uint64 PlayerId = 0xF123456789ABCDEFull;
	static constexpr uint64 Session = 0x1020304050607080ull;
	static TsRepClientWire::FHeader Header(uint64 WireSession = Session)
	{
		return {7777, 34001, PlayerId, WireSession, 17};
	}
	static bool Validate(FTsRepWriter& Writer, TsRepWireCompat::FValidatedClientDatagram& Out)
	{
		return TsRepWireCompat::ValidateClientDatagram(Writer.GetBuffer(), Writer.GetDataSize(), true, Out);
	}
	static FTsRepReader PayloadReader(FTsRepWriter& Writer)
	{
		constexpr SIZE_T PrefixBytes = sizeof(uint8) + sizeof(uint64) + sizeof(uint16) +
			sizeof(uint8) + sizeof(EClientSendMessageType) + sizeof(uint16) + sizeof(uint64);
		return FTsRepReader(Writer.GetBuffer() + PrefixBytes, Writer.GetDataSize() - PrefixBytes, false);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientReconnectFailureCommandTest,
	"RepMultiThreads.IPv6.ClientWire.ReconnectFailureCommand", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientReconnectFailureCommandTest::RunTest(const FString& Parameters)
{
	TestEqual(TEXT("router-unreachable preserves negotiated alternate port"),
		TsRepClientReconnectFailure::BuildCommand(true, 19527),
		FString(TEXT("ClientReturnToMainMenu ReconnectFailed RouterUnreachable:port=19527")));
	TestEqual(TEXT("generic reconnect remains unchanged"),
		TsRepClientReconnectFailure::BuildCommand(false, 19527),
		FString(TEXT("ClientReturnToMainMenu ReconnectFailed")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepProductionClientSerializersTest,
	"RepMultiThreads.IPv6.ClientWire.ProductionSerializers", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepProductionClientSerializersTest::RunTest(const FString& Parameters)
{
	using namespace TsRepClientWireTests;
	TsRepWireCompat::FValidatedClientDatagram Parsed;
	const FGuid Secret(1, 2, 3, 4), Challenge(5, 6, 7, 8);
	FTsRepWriter Port;
	TestTrue(TEXT("production port serializer"), TsRepClientWire::WriteControl(Port, Header(0), Msg_Port,
		49152, FNetworkGUID(), FGuid(), Session, Secret));
	TestTrue(TEXT("port accepted by real receive validator"), Validate(Port, Parsed));
	TestEqual(TEXT("port carries opaque identity once"), Parsed.PlayerId, PlayerId);
	TestEqual(TEXT("port advertises v3"), Parsed.ProtocolVersion, uint32(3));
	TestEqual(TEXT("port includes mandatory opaque feature"), Parsed.FeatureBits & TsRepWireCompat::TsRepRequiredFeatureBitsV3,
		TsRepWireCompat::TsRepRequiredFeatureBitsV3);
	TestFalse(TEXT("port exact-size suffix rejected"), [&]() { Port << uint8(0); return Validate(Port, Parsed); }());

	FTsRepWriter Proof;
	TestTrue(TEXT("production proof serializer"), TsRepClientWire::WriteControl(Proof, Header(), Msg_HandShake,
		-1, FNetworkGUID(), Challenge, Session, FGuid()));
	TestTrue(TEXT("proof accepted"), Validate(Proof, Parsed));
	TestEqual(TEXT("proof opaque identity"), Parsed.PlayerId, PlayerId);

	for (EClientSendMessageType Type : {Msg_GlobalAck, Msg_PlayerSpecifyAck, Msg_RawDataPacketIDMissingCheck,
		Msg_DividedPacketIDMissing, Msg_DividedPacketIDAcked, Msg_ObjSpecifyAck, Msg_NetGUIDAck, Msg_NetGUIDNotAck})
	{
		FTsRepWriter Ack;
		FNetworkGUID GUID;
		if (Type == Msg_ObjSpecifyAck || Type == Msg_NetGUIDAck || Type == Msg_NetGUIDNotAck) GUID.ObjectId = 1234;
		TestTrue(TEXT("control writer"), TsRepClientWire::WriteControl(Ack, Header(), Type, 42, GUID, FGuid(), 0, FGuid()));
		TestTrue(TEXT("all ack/recovery kinds pass validator"), Validate(Ack, Parsed));
		TestEqual(TEXT("all ack/recovery kinds retain player"), Parsed.PlayerId, PlayerId);
	}

	for (EClientSendMessageType Type : {Msg_ServerRPC, Msg_ObjServerRPC})
	{
		for (ETsRPCReliability Reliability : {ETsRPCReliability::Unreliable, ETsRPCReliability::ReliableToAll})
		{
			FTsRepWriter RPC;
			FNetworkGUID GUID; GUID.ObjectId = 127;
			TArray<uint8> Payload{127, 2, 0, 99}; // compact object id + uint16 function id + argument
			TestTrue(TEXT("production RPC writer"), TsRepClientWire::WriteRPC(RPC, Header(), Type,
				GUID, 0x1234, Reliability, 9, Payload));
			TestTrue(TEXT("all RPC kinds/reliabilities accepted"), Validate(RPC, Parsed));
			TestEqual(TEXT("RPC retains identity before NetGUID"), Parsed.PlayerId, PlayerId);
			FTsRepReader Reader = PayloadReader(RPC);
			FNetworkGUID DecodedGuid; uint16 MessageId = 0; ETsRPCReliability DecodedReliability;
			Reader << DecodedGuid; Reader << MessageId; Reader << DecodedReliability;
			TestEqual(TEXT("RPC NetGUID aligned"), DecodedGuid.ObjectId, GUID.ObjectId);
			TestEqual(TEXT("RPC message id aligned"), MessageId, uint16(0x1234));
			TestEqual(TEXT("RPC reliability aligned"), uint8(DecodedReliability), uint8(Reliability));
			if (Reliability != ETsRPCReliability::Unreliable)
			{
				REL_RPCID_TYPE ReliableId = 0; Reader << ReliableId;
				TestEqual(TEXT("RPC resend id aligned"), ReliableId, REL_RPCID_TYPE(9));
			}
			TestEqual(TEXT("RPC payload preserved"), Reader.GetSizeLeft(), SIZE_T(Payload.Num()));
		}
	}

	FTsRepClientReliabilityReport Report;
	Report.GapDelta = 0x1122334455667788ull; Report.ExpectedDelta = 29;
	Report.ObjMaxWaitMs = 480; Report.RealTimeLossPercent = 23;
	FTsRepWriter Telemetry;
	TestTrue(TEXT("production report serializer"), TsRepClientWire::WriteReliabilityReport(Telemetry, Header(), Report));
	TestTrue(TEXT("report accepted"), Validate(Telemetry, Parsed));
	TestEqual(TEXT("report player separate from GapDelta"), Parsed.PlayerId, PlayerId);
	FTsRepReader ReportReader = PayloadReader(Telemetry);
	uint64 Gap = 0; ReportReader << Gap;
	TestEqual(TEXT("report first payload intact"), Gap, Report.GapDelta);

	FTsRepWriter Heartbeat;
	TestTrue(TEXT("production heartbeat serializer"), TsRepClientWire::WriteHeartbeat(Heartbeat, Header()));
	TestTrue(TEXT("heartbeat accepted"), Validate(Heartbeat, Parsed));
	TestEqual(TEXT("heartbeat identity"), Parsed.PlayerId, PlayerId);
	for (int32 MissingField = 0; MissingField < 4; ++MissingField)
	{
		auto Invalid = Header();
		if (MissingField == 0) Invalid.PlayerId = 0;
		if (MissingField == 1) Invalid.DSPort = 0;
		if (MissingField == 2) Invalid.ConnectionPort = 0;
		if (MissingField == 3) Invalid.WireSessionId = 0;
		FTsRepWriter Rejected;
		TestFalse(TEXT("missing identity/session/port never emitted"), TsRepClientWire::WriteHeartbeat(Rejected, Invalid));
		TestEqual(TEXT("rejected serializer writes no bytes"), Rejected.GetDataSize(), SIZE_T(0));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepOpaqueIdentityAllocatorTest,
	"RepMultiThreads.IPv6.ClientWire.IdentityAllocator", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepOpaqueIdentityAllocatorTest::RunTest(const FString& Parameters)
{
	FTsRepPlayerIdentityAllocator Allocator;
	TArray<uint64> Ids; Ids.SetNumZeroed(4096);
	ParallelFor(Ids.Num(), [&](int32 Index) { Ids[Index] = Allocator.Allocate(); });
	TSet<uint64> Unique;
	for (uint64 Id : Ids) { TestNotEqual(TEXT("concurrent allocation never returns zero"), Id, uint64(0)); Unique.Add(Id); }
	TestEqual(TEXT("all concurrent allocations unique"), Unique.Num(), Ids.Num());
	FTsRepPlayerIdentityAllocator NearExhaustion(MAX_uint64 - 1);
	TestEqual(TEXT("last namespace value remains usable"), NearExhaustion.Allocate(), MAX_uint64);
	TestEqual(TEXT("exhaustion fails instead of identity reuse"), NearExhaustion.Allocate(), uint64(0));
	TestEqual(TEXT("exhaustion stays failed"), NearExhaustion.Allocate(), uint64(0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientBootstrapNegotiationTest,
	"RepMultiThreads.IPv6.ClientWire.BootstrapNegotiation", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientBootstrapNegotiationTest::RunTest(const FString& Parameters)
{
	using namespace TsRepClientWireTests;
	for (const TCHAR* Address : {TEXT("192.0.2.22"), TEXT("2001:db8::22")})
	{
		FTsRepEndpointKey Endpoint;
		TestTrue(TEXT("primary family represented without player packing"), FTsRepEndpointKey::Parse(Address, 7777, Endpoint));
		FTsRepWriter Writer;
		TestTrue(TEXT("production bootstrap serializer"), TsRepClientWire::WriteBootstrap(Writer, PlayerId, FGuid(1,2,3,4)));
		TsRepWireCompat::FEndpointBootstrapFrame Parsed;
		TestTrue(TEXT("either primary family accepts bootstrap"), TsRepWireCompat::ParseEndpointBootstrapFrame(
			Writer.GetBuffer(), Writer.GetDataSize(), Parsed, 1) == TsRepWireCompat::EEndpointBootstrapFrameResult::Valid);
		TestEqual(TEXT("bootstrap identity independent of family"), Parsed.PlayerId, PlayerId);
		// A complete v2 frame has the same physical fields, but cannot claim v3 semantics by
		// spoofing the mandatory bit or by widening the configured compatibility window.
		const uint32 V2 = 2;
		FMemory::Memcpy(Writer.GetBuffer() + sizeof(uint64) + sizeof(uint8) + sizeof(uint64) + sizeof(FGuid), &V2, sizeof(V2));
		TestTrue(TEXT("v2 spoofed opaque feature rejected"), TsRepWireCompat::ParseEndpointBootstrapFrame(
			Writer.GetBuffer(), Writer.GetDataSize(), Parsed, MAX_uint32) == TsRepWireCompat::EEndpointBootstrapFrameResult::Incompatible);
		TestEqual(TEXT("rejection retains actual remote revision"), Parsed.ProtocolVersion, V2);
	}
	TestFalse(TEXT("v3 missing opaque capability rejected"), TsRepWireCompat::IsCompatibleProtocol(3,
		TsRepWireCompat::TsRepAdvertisedFeatureBits & ~TsRepWireCompat::TsRepFeature_OpaquePlayerIdentity, 1));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientSnapshotLifetimeTest,
	"RepMultiThreads.IPv6.ClientWire.SnapshotLifetimeAndRollback", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientSnapshotLifetimeTest::RunTest(const FString& Parameters)
{
	FTsRepEndpointKey Primary;
	TestTrue(TEXT("scoped IPv6 destination"), FTsRepEndpointKey::Parse(TEXT("fe80::1%7"), 7777, Primary, true));
	FInitRouterSocketData Snapshot{Primary, 7777, 5, 100};
	Primary.Address[15] = 2; Primary.ScopeId = 8; Primary.Port = 8888;
	TestEqual(TEXT("queued snapshot retains address"), Snapshot.Endpoint.Address[15], uint8(1));
	TestEqual(TEXT("queued snapshot retains interface"), Snapshot.Endpoint.ScopeId, uint32(7));
	TestEqual(TEXT("queued snapshot retains port"), Snapshot.Endpoint.Port, uint16(7777));
	TestTrue(TEXT("matching primary+generation accepted"), TsRepClientStartupPolicy::CanApplySnapshot(5, 100, 5, 100, false));
	TestFalse(TEXT("pre-bootstrap queue rejected after credential install"), TsRepClientStartupPolicy::CanApplySnapshot(4, 100, 5, 100, false));
	TestFalse(TEXT("reconnecting successor rejects predecessor queue"), TsRepClientStartupPolicy::CanApplySnapshot(5, 100, 5, 101, false));
	TestFalse(TEXT("failure blocks queued retry"), TsRepClientStartupPolicy::CanApplySnapshot(5, 100, 5, 100, true));
	TestFalse(TEXT("unowned queue rejected"), TsRepClientStartupPolicy::CanApplySnapshot(5, 0, 5, 0, false));
	FTsRepEndpointKey IPv4; FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), 7777, IPv4, true);
	TestFalse(TEXT("family change recreates socket"), TsRepClientStartupPolicy::CanReuseSocket(Snapshot.Endpoint, 7777, IPv4, 7777));
	TestFalse(TEXT("DS travel port change reinitializes"), TsRepClientStartupPolicy::CanReuseSocket(IPv4, 7777, IPv4, 7778));
	TestTrue(TEXT("exact destination may reuse socket"), TsRepClientStartupPolicy::CanReuseSocket(IPv4, 7777, IPv4, 7777));
	TsRepClientHandshakePolicy::FEndpointHandshakeState State;
	State.InstallBootstrapSecret(FGuid(1,2,3,4)); State.OnSocketCreated();
	TsRepClientHandshakePolicy::FPortRequest Request;
	State.BeginOrReusePortRequest(99, Request);
	uint64 Generation = 0; const FGuid Challenge(5,6,7,8);
	State.TryQueueChallenge(99, Challenge, Generation);
	TsRepClientStartupPolicy::ClearFailedHandshake(State);
	TestFalse(TEXT("startup rollback removes credential"), State.HasBootstrapSecret());
	TestFalse(TEXT("startup rollback removes socket readiness"), State.IsSocketActive());
	TestFalse(TEXT("startup rollback rejects delayed proof"), State.CanSendProof(99, Generation, Challenge));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientProductionStartupRollbackTest,
	"RepMultiThreads.IPv6.ClientWire.ProductionStartupRollback", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientProductionStartupRollbackTest::RunTest(const FString& Parameters)
{
	const uint64 RollbacksBefore = TsRepIPv6Diagnostics::Snapshot().Get(TsRepIPv6Diagnostics::EEvent::StartupRollback);
	TUniquePtr<FTsRepRunnable> Runnable = MakeUnique<FTsRepRunnable>();
	Runnable->ClientPrimarySessionToken = 100;
	Runnable->ClientSessionGeneration.Store(5);
	Runnable->ClientPlayerId.Store(42);
	Runnable->ActiveWireSessionId.Store(99);
	Runnable->PendingWireSessionActivationId = 100;
	Runnable->PendingWireSessionActivationSocketGeneration = 1;
	Runnable->PendingWireSessionActivationGeneration = 5;
	Runnable->ClientEndpointHandshakeState.InstallBootstrapSecret(FGuid(1,2,3,4));
	Runnable->ClientEndpointHandshakeState.OnSocketCreated();
	TsRepClientHandshakePolicy::FPortRequest Request;
	Runnable->ClientEndpointHandshakeState.BeginOrReusePortRequest(99, Request);
	FString SocketError;
	Runnable->ClientSocket = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
	TestNotNull(TEXT("isolated partial socket is allocated"), Runnable->ClientSocket);
	int32 CloseRequests = 0; uint64 CapturedToken = 0; FString CapturedReason;
	Runnable->ClientStartupFailureCloseForTests = [&](uint64 Token, const FString& Reason)
	{
		++CloseRequests; CapturedToken = Token; CapturedReason = Reason;
	};
	AddExpectedError(TEXT("TsRep.SecondarySocketStartupFailed: secondary startup rolled back"), EAutomationExpectedErrorFlags::Contains, 2);
	Runnable->FailClientSecondaryStartup(TEXT("TsRep.SecondarySocketStartupFailed"));
	TestNull(TEXT("production rollback destroyed partial socket"), Runnable->ClientSocket);
	TestFalse(TEXT("production rollback removed destination"), Runnable->RemoteServerAddress.IsValid());
	TestFalse(TEXT("production rollback retired bootstrap"), Runnable->ClientEndpointHandshakeState.HasBootstrapSecret());
	TestEqual(TEXT("production rollback revoked player identity"), Runnable->ClientPlayerId.Load(), PLAYER_UNIQUE_TYPE(0));
	TestEqual(TEXT("production rollback revoked wire session"), Runnable->ActiveWireSessionId.Load(), uint64(0));
	TestEqual(TEXT("production rollback revoked pending activation"), Runnable->PendingWireSessionActivationId, uint64(0));
	TestTrue(TEXT("production rollback retired queued generation"), Runnable->ClientSessionGeneration.Load() > 5);
	TestTrue(TEXT("production rollback blocks further proof"), Runnable->bIncompatibleKickCommitted);
	TestEqual(TEXT("one primary close effect scheduled"), CloseRequests, 1);
	TestEqual(TEXT("exact primary captured for close"), CapturedToken, uint64(100));
	TestEqual(TEXT("explicit startup reason delivered"), CapturedReason, FString(TEXT("TsRep.SecondarySocketStartupFailed")));
	TestTrue(TEXT("captured primary may close"), TsRepClientStartupPolicy::CanCloseFailedPrimary(CapturedToken, 100, false));
	TestFalse(TEXT("delayed close cannot close reconnect successor"), TsRepClientStartupPolicy::CanCloseFailedPrimary(CapturedToken, 101, false));
	TestFalse(TEXT("closed predecessor not closed twice"), TsRepClientStartupPolicy::CanCloseFailedPrimary(CapturedToken, 100, true));

	// Reproduce the scheduling gap: the game thread has installed primary 101 but the worker
	// still holds the endpoint/socket belonging to primary 100. Even an invalid old endpoint
	// must be rejected before startup validation can schedule a close of the successor.
	Runnable->ClientPrimarySessionToken = 101;
	Runnable->ClientSocketPrimarySessionToken = 100;
	Runnable->ServerEndpointPrimarySessionToken = 100;
	Runnable->ClientPlayerId.Store(43);
	Runnable->bIncompatibleKickCommitted = false;
	Runnable->ClientSocket = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536);
	FSocket* PredecessorSocket = Runnable->ClientSocket;
	TestNotNull(TEXT("predecessor socket fixture"), PredecessorSocket);
	TestFalse(TEXT("stale socket cannot emit successor control traffic"), Runnable->CanSendClientMessage(0, true));
	TestFalse(TEXT("stale endpoint recreation rejected"), Runnable->ReCreateClientSocket(FTsRepEndpointKey{}, 100));
	TestEqual(TEXT("stale endpoint did not schedule successor close"), CloseRequests, 1);
	TestEqual(TEXT("stale endpoint did not erase successor identity"), Runnable->ClientPlayerId.Load(), PLAYER_UNIQUE_TYPE(43));
	TestTrue(TEXT("stale endpoint did not mutate worker socket"), Runnable->ClientSocket == PredecessorSocket);
	TestFalse(TEXT("stale endpoint did not mark successor failed"), Runnable->bIncompatibleKickCommitted);
	TestFalse(TEXT("uncaptured endpoint cannot enter startup"), TsRepClientStartupPolicy::CanUsePrimaryEndpoint(0, 101, false));
	TestTrue(TEXT("matching successor endpoint may start"), TsRepClientStartupPolicy::CanUsePrimaryEndpoint(101, 101, false));

	// Fail the actual recreation after the destination has been materialized. This covers
	// the factory's null result and its caller, not just direct invocation of rollback.
	int32 FactoryAttempts = 0;
	FName RequestedProtocol;
	Runnable->ClientSocketFactoryForTests = [&](const FName& Protocol, FString& OutError) -> FSocket*
	{
		++FactoryAttempts;
		RequestedProtocol = Protocol;
		OutError = TEXT("injected client socket failure");
		return nullptr;
	};
	FTsRepEndpointKey SuccessorEndpoint;
	TestTrue(TEXT("successor endpoint fixture"), FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), 7777, SuccessorEndpoint, true));
	Runnable->ServerEndpoint = SuccessorEndpoint;
	Runnable->ServerEndpointPrimarySessionToken = 101;
	Runnable->ServerPort.Store(7777);
	Runnable->ClientEndpointHandshakeState.InstallBootstrapSecret(FGuid(1,2,3,4));
	Runnable->ClientEndpointHandshakeState.OnSocketCreated();
	Runnable->ClientEndpointHandshakeState.BeginOrReusePortRequest(101, Request);
	Runnable->ActiveWireSessionId.Store(101);
	Runnable->PendingWireSessionActivationId = 102;
	Runnable->PendingWireSessionActivationSocketGeneration = 2;
	Runnable->PendingWireSessionActivationGeneration = Runnable->ClientSessionGeneration.Load();
	const uint32 GenerationBeforeFactoryFailure = Runnable->ClientSessionGeneration.Load();
	AddExpectedError(TEXT("TsRep.SecondarySocketStartupFailed IPv4: injected client socket failure"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(TEXT("real socket recreation reports factory failure"), Runnable->ReCreateClientSocket(SuccessorEndpoint, 101));
	TestEqual(TEXT("production path invoked injected factory once"), FactoryAttempts, 1);
	TestTrue(TEXT("factory receives endpoint family"), RequestedProtocol == FNetworkProtocolTypes::IPv4);
	TestNull(TEXT("factory failure leaves no predecessor or partial socket"), Runnable->ClientSocket);
	TestFalse(TEXT("factory failure removes materialized destination"), Runnable->RemoteServerAddress.IsValid());
	TestFalse(TEXT("factory failure retires credential"), Runnable->ClientEndpointHandshakeState.HasBootstrapSecret());
	TestFalse(TEXT("factory failure retires socket readiness"), Runnable->ClientEndpointHandshakeState.IsSocketActive());
	TestEqual(TEXT("factory failure revokes identity"), Runnable->ClientPlayerId.Load(), PLAYER_UNIQUE_TYPE(0));
	TestEqual(TEXT("factory failure revokes active session"), Runnable->ActiveWireSessionId.Load(), uint64(0));
	TestEqual(TEXT("factory failure clears pending activation"), Runnable->PendingWireSessionActivationId, uint64(0));
	TestEqual(TEXT("factory failure clears pending socket generation"), Runnable->PendingWireSessionActivationSocketGeneration, uint64(0));
	TestEqual(TEXT("factory failure clears pending session generation"), Runnable->PendingWireSessionActivationGeneration, uint32(0));
	TestEqual(TEXT("factory failure clears endpoint owner"), Runnable->ServerEndpointPrimarySessionToken, uint64(0));
	TestEqual(TEXT("factory failure clears destination port"), Runnable->ServerPort.Load(), uint16(0));
	TestTrue(TEXT("factory failure advances queued generation"), Runnable->ClientSessionGeneration.Load() > GenerationBeforeFactoryFailure);
	TestTrue(TEXT("factory failure blocks later startup work"), Runnable->bIncompatibleKickCommitted);
	TestEqual(TEXT("factory failure schedules one additional primary close"), CloseRequests, 2);
	TestEqual(TEXT("Production startup failures update the rollout diagnostic"),
		TsRepIPv6Diagnostics::Snapshot().Get(TsRepIPv6Diagnostics::EEvent::StartupRollback)-RollbacksBefore, uint64(2));
	TestEqual(TEXT("factory failure captures current primary"), CapturedToken, uint64(101));
	TestEqual(TEXT("factory failure propagates explicit reason"), CapturedReason, FString(TEXT("TsRep.SecondarySocketStartupFailed")));
	return true;
}

extern float GRPCAckedTimeoutSeconds;
extern int32 GRPCAckedTryCountMax;
extern float GClientProofRetryStallPauseSeconds;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientReliableRPCStallTest,
	"RepMultiThreads.IPv6.ClientWire.ReliableRPCStallRecovery",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientReliableRPCStallTest::RunTest(const FString& Parameters)
{
	FTsRepCache& Cache = FTsRep::Cache();
	auto& Tracker = Cache.ReliableRPCs;
	if (!TestEqual(TEXT("stall fixture requires no live pending receipts"), Tracker.NumPending(), 0) ||
		!TestFalse(TEXT("stall fixture requires a healthy tracker"), Tracker.HasTerminalFailure())) return false;
	const double SavedHeartbeat = Cache.ClientGameThreadHeartbeatSeconds.Load();
	const uint32 SavedReceiveTime = Cache.ClientReceivedRawPacketTimeSeconds.Load();
	const uint16 SavedPing = Cache.LocalClientPingMs.Load();
	const float SavedTimeout = GRPCAckedTimeoutSeconds;
	const int32 SavedLimit = GRPCAckedTryCountMax;
	const float SavedStallThreshold = GClientProofRetryStallPauseSeconds;
	ON_SCOPE_EXIT
	{
		Tracker.Reset();
		Cache.ClientGameThreadHeartbeatSeconds = SavedHeartbeat;
		Cache.ClientReceivedRawPacketTimeSeconds = SavedReceiveTime;
		Cache.LocalClientPingMs = SavedPing;
		GRPCAckedTimeoutSeconds = SavedTimeout;
		GRPCAckedTryCountMax = SavedLimit;
		GClientProofRetryStallPauseSeconds = SavedStallThreshold;
	};
	Tracker.Reset();
	Cache.LocalClientPingMs = 0;
	Cache.ClientReceivedRawPacketTimeSeconds = 0;
	GRPCAckedTimeoutSeconds = 3.0f;
	GRPCAckedTryCountMax = 3;
	GClientProofRetryStallPauseSeconds = 5.0f;
	auto Runnable = MakeUnique<FTsRepRunnable>();
	Runnable->ClientPrimarySessionToken = 105;
	Runnable->ClientSocketPrimarySessionToken = 105;
	Runnable->ServerEndpointPrimarySessionToken = 105;
	Runnable->ActiveWireSessionId.Store(68);
	Runnable->ClientSessionGeneration.Store(9);
	FString SocketError;
	Runnable->ClientSocket = TsRepSocket::CreateBound(
		FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
	if (!TestNotNull(TEXT("stall fixture owns an isolated socket"), Runnable->ClientSocket)) return false;
	int32 CloseRequests = 0;
	uint64 ClosedToken = 0;
	FString CloseReason;
	int32 Sends = 0;
	TArray<uint8> RetriedBytes;
	Runnable->ClientStartupFailureCloseForTests = [&](uint64 Token, const FString& Reason)
	{
		++CloseRequests;
		ClosedToken = Token;
		CloseReason = Reason;
	};
	Runnable->ClientReliableReceiveBacklogForTests = []() { return false; };
	Runnable->ClientReliableResendForTests = [&](const TArray<uint8>& Bytes)
	{
		++Sends;
		RetriedBytes = Bytes;
		return 0; // Avoid global runnable statistics; observe the production resend hook.
	};
	auto TickRetries = [&]()
	{
		Async(EAsyncExecution::ThreadPool, [&]() { Runnable->ClientHandlePendingAckedBuffer(); }).Wait();
	};
	const TArray<uint8> Packet{9, 8, 7, 6};
	// A receipt already on its final ACK window survives repeated worker ticks during
	// each observed stall length, then receives a fresh window measured from recovery.
	for (const double StallSeconds : {19.0, 44.0, 60.0})
	{
		const uint32 Id = Tracker.AllocateId();
		Tracker.Track(Id, Packet);
		Tracker.PendingAcks[Id].TryCount = 3;
		const double OldTime = FPlatformTime::Seconds() - StallSeconds;
		Tracker.PendingAcks[Id].TimeStamp = OldTime;
		Cache.ClientGameThreadHeartbeatSeconds = OldTime;
		TickRetries();
		TickRetries();
		TestEqual(TEXT("stall does not consume extra retries"), Sends, 0);
		TestEqual(TEXT("stall does not close the primary"), CloseRequests, 0);
		TestFalse(TEXT("stall does not latch terminal failure"), Tracker.HasTerminalFailure());
		TestEqual(TEXT("stall retains the proven wire"), Runnable->ActiveWireSessionId.Load(), uint64(68));
		TestEqual(TEXT("stall retains endpoint generation"), Runnable->ClientSessionGeneration.Load(), uint32(9));
		const double ResumedAt = FPlatformTime::Seconds();
		Cache.ClientGameThreadHeartbeatSeconds = ResumedAt;
		TickRetries();
		const FRPCPendingAckData* Pending = Tracker.PendingAcks.Find(Id);
		if (!TestNotNull(TEXT("recovery retains the receipt"), Pending)) return false;
		TestTrue(TEXT("ACK window begins at recovery, not at stall entry"), Pending->TimeStamp >= ResumedAt);
		const double RestartedAt = Pending->TimeStamp;
		TestEqual(TEXT("recovery preserves spent retries"), Pending->TryCount, 3);
		TestTrue(TEXT("recovery preserves receipt bytes"), Pending->Buffer == Packet);
		TickRetries();
		TestEqual(TEXT("healthy ticks do not renew the deadline"), Tracker.PendingAcks[Id].TimeStamp, RestartedAt);
		Tracker.Acknowledge(Id);
		TickRetries();
		TestEqual(TEXT("post-stall ACK retires the original receipt"), Tracker.NumPending(), 0);
		TestEqual(TEXT("post-stall ACK keeps primary open"), CloseRequests, 0);
	}

	// Explicit map loading also pauses with an unset heartbeat. Recovery preserves
	// the remaining retry and a genuinely missing ACK still terminates the session.
	const uint32 NeverAcked = Tracker.AllocateId();
	Tracker.Track(NeverAcked, Packet);
	Tracker.PendingAcks[NeverAcked].TryCount = 2;
	Tracker.PendingAcks[NeverAcked].TimeStamp = FPlatformTime::Seconds() - 60.0;
	Cache.ClientGameThreadHeartbeatSeconds = 0.0;
	Runnable->bReconnectWatchdogPausedForMapLoad = true;
	TickRetries();
	TestEqual(TEXT("map load does not consume a retry"), Sends, 0);
	Runnable->bReconnectWatchdogPausedForMapLoad = false;
	Cache.ClientGameThreadHeartbeatSeconds = FPlatformTime::Seconds();
	TickRetries();
	Tracker.PendingAcks[NeverAcked].TimeStamp = FPlatformTime::Seconds() - 4.0;
	TickRetries();
	TestEqual(TEXT("missing ACK consumes the remaining retry"), Sends, 1);
	TestTrue(TEXT("resend uses byte-identical payload"), RetriedBytes == Packet);
	TestEqual(TEXT("remaining retry keeps the original receipt ID"), Tracker.PendingAcks[NeverAcked].TryCount, 3);
	// 最后一次重试的 ACK 窗口到期后，DrainOldestTimedOut 会锁定终止状态。
	// 若主连接仍有近期流量，应保留会话并重新开始有限次数的回执重试。
	const double HealthyTerminalTime = FPlatformTime::Seconds();
	Cache.ClientReceivedRawPacketTimeSeconds = static_cast<uint32>(HealthyTerminalTime);
	Tracker.PendingAcks[NeverAcked].TryCount = GRPCAckedTryCountMax;
	Tracker.PendingAcks[NeverAcked].TimeStamp = HealthyTerminalTime - 4.0;
	TickRetries();
	TestEqual(TEXT("healthy primary survives terminal tick"), CloseRequests, 0);
	TestFalse(TEXT("healthy primary clears terminal latch"), Tracker.HasTerminalFailure());
	const FRPCPendingAckData* Retained = Tracker.PendingAcks.Find(NeverAcked);
	if (!TestNotNull(TEXT("healthy primary retains original receipt"), Retained)) return false;
	TestEqual(TEXT("healthy primary retains pending receipt count"), Tracker.NumPending(), 1);
	TestEqual(TEXT("healthy primary restarts receipt retries"), Retained->TryCount, 0);
	TestTrue(TEXT("healthy primary retains receipt bytes"), Retained->Buffer == Packet);
	TestTrue(TEXT("healthy primary restarts the ACK timeout"), Retained->TimeStamp >= HealthyTerminalTime);
	TestEqual(TEXT("healthy primary retains active wire"), Runnable->ActiveWireSessionId.Load(), uint64(68));
	TestEqual(TEXT("healthy primary retains endpoint generation"), Runnable->ClientSessionGeneration.Load(), uint32(9));

	// 即使终止状态在上一轮已锁定，主连接恢复流量后也应走相同的恢复路径。
	const double PrelatchedTerminalTime = FPlatformTime::Seconds();
	Cache.ClientReceivedRawPacketTimeSeconds = static_cast<uint32>(PrelatchedTerminalTime);
	Tracker.PendingAcks[NeverAcked].TryCount = GRPCAckedTryCountMax;
	Tracker.PendingAcks[NeverAcked].TimeStamp = PrelatchedTerminalTime - 4.0;
	Tracker.bTerminalFailure = true;
	TickRetries();
	TestEqual(TEXT("prelatched healthy primary remains open"), CloseRequests, 0);
	TestFalse(TEXT("prelatched healthy primary clears terminal latch"), Tracker.HasTerminalFailure());
	const FRPCPendingAckData* PrelatchedRetained = Tracker.PendingAcks.Find(NeverAcked);
	if (!TestNotNull(TEXT("prelatched healthy primary retains receipt"), PrelatchedRetained)) return false;
	TestEqual(TEXT("prelatched healthy primary restarts retries"), PrelatchedRetained->TryCount, 0);
	TestTrue(TEXT("prelatched healthy primary retains receipt bytes"), PrelatchedRetained->Buffer == Packet);
	TestTrue(TEXT("prelatched healthy primary restarts the ACK timeout"), PrelatchedRetained->TimeStamp >= PrelatchedTerminalTime);

	// 主连接流量过期后，相同的终止路径仍应关闭对应的主连接。
	Cache.ClientReceivedRawPacketTimeSeconds = 0;
	Tracker.PendingAcks[NeverAcked].TryCount = GRPCAckedTryCountMax;
	Tracker.PendingAcks[NeverAcked].TimeStamp = FPlatformTime::Seconds() - 4.0;
	const uint32 StaleGenerationBeforeClose = Runnable->ClientSessionGeneration.Load();
	AddExpectedError(TEXT("TsRep.ReliableRPCFailure: secondary startup rolled back"),
		EAutomationExpectedErrorFlags::Contains, 1);
	TickRetries();
	TestEqual(TEXT("missing ACK eventually closes exactly once"), CloseRequests, 1);
	TestEqual(TEXT("failure closes its captured primary"), ClosedToken, uint64(105));
	TestEqual(TEXT("failure retains reliable-RPC reason"), CloseReason, FString(TEXT("TsRep.ReliableRPCFailure")));
	TestEqual(TEXT("failure revokes the old wire"), Runnable->ActiveWireSessionId.Load(), uint64(0));
	TestTrue(TEXT("stale terminal failure advances session generation"),
		Runnable->ClientSessionGeneration.Load() > StaleGenerationBeforeClose);
	TickRetries();
	TestEqual(TEXT("stale terminal failure closes only once"), CloseRequests, 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientPendingReliableRebindTest,
	"RepMultiThreads.IPv6.ClientWire.PendingReliableRebindFailsClosed",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientPendingReliableRebindTest::RunTest(const FString& Parameters)
{
	FTsRepCache& Cache = FTsRep::Cache();
	FTsRepReliableRpcTracker& ReliableRPCs = Cache.ReliableRPCs;
	const double SavedHeartbeat = Cache.ClientGameThreadHeartbeatSeconds.Load();
	Cache.ClientGameThreadHeartbeatSeconds = 0.0; // This fixture tests peer silence, not a local stall.
	const uint32 SavedReceiveTime = Cache.ClientReceivedRawPacketTimeSeconds.Load();
	const uint16 SavedDSPort = Cache.ServerDSPort;
	const uint16 SavedPingMs = Cache.LocalClientPingMs.Load();
	const uint32 SavedDeliveredGeneration = Cache.ClientReconnectFailureDeliveredGeneration.Load();
	const float SavedAckTimeout = GRPCAckedTimeoutSeconds;
	const int32 SavedRetryLimit = GRPCAckedTryCountMax;
	ReliableRPCs.Reset();
	ON_SCOPE_EXIT
	{
		ReliableRPCs.Reset();
		Cache.ClientReceivedRawPacketTimeSeconds = SavedReceiveTime;
		Cache.ClientGameThreadHeartbeatSeconds = SavedHeartbeat;
		Cache.ServerDSPort = SavedDSPort;
		Cache.LocalClientPingMs = SavedPingMs;
		Cache.ClientReconnectFailureDeliveredGeneration = SavedDeliveredGeneration;
		GRPCAckedTimeoutSeconds = SavedAckTimeout;
		GRPCAckedTryCountMax = SavedRetryLimit;
	};
	const TArray<uint8> Packet{1, 2, 3};
	auto QueueUnacknowledgedRPC = [&]() -> REL_RPCID_TYPE
	{
		const REL_RPCID_TYPE Id = ReliableRPCs.AllocateId();
		TestTrue(TEXT("rebind fixture reserves a reliable receipt"), Id != 0);
		ReliableRPCs.Track(Id, Packet);
		TestEqual(TEXT("rebind fixture has one outstanding RPC"), ReliableRPCs.NumPending(), 1);
		return Id;
	};
	FTsRepEndpointKey Endpoint;
	if (!TestTrue(TEXT("loopback endpoint fixture"),
		FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), 7777, Endpoint, true))) return false;
	ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!TestNotNull(TEXT("socket subsystem"), SocketSubsystem)) return false;
	AddExpectedError(TEXT("TsRep.ReliableRPCRebindPending: secondary startup rolled back"),
		EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("TsRep.ReliableRPCFailure: secondary startup rolled back"),
		EAutomationExpectedErrorFlags::Contains, 1);

	// A transient silent secondary route must retain both the proven wire and its
	// buffered receive work while the reliable RPC can still be acknowledged.
	{
		auto Runnable = MakeUnique<FTsRepRunnable>();
		Runnable->ClientPrimarySessionToken = 100;
		Runnable->ClientSocketPrimarySessionToken = 100;
		Runnable->ClientPlayerId.Store(42);
		Runnable->ActiveWireSessionId.Store(99);
		Runnable->ServerEndpoint = Endpoint;
		Runnable->ServerEndpointPrimarySessionToken = 100;
		Runnable->ServerPort.Store(7777);
		Runnable->ClientEndpointHandshakeState.InstallBootstrapSecret(FGuid(1, 2, 3, 4));
		Runnable->ClientEndpointHandshakeState.OnSocketCreated();
		FString SocketError;
		Runnable->ClientSocket = TsRepSocket::CreateBound(
			FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
		if (!TestNotNull(TEXT("watchdog fixture owns an isolated socket"), Runnable->ClientSocket))
		{
			AddError(SocketError);
			return false;
		}
		Runnable->ClientCreateSocketTime = FPlatformTime::Seconds();
		Runnable->RemoteServerAddress = Endpoint.ToInternetAddr(SocketSubsystem);
		if (!TestTrue(TEXT("watchdog fixture has a typed router address"),
			Runnable->RemoteServerAddress.IsValid())) return false;
		Runnable->RemoteServerAddress->SetPort(TS_REP_ROUTER_PORT);
		Cache.ServerDSPort = 7777;
		Cache.ClientReceivedRawPacketTimeSeconds = 0;
		const uint8 BufferedByte = 0x5a;
		Runnable->ReceivedRawDataList.Add(MakeShared<FClientSideRawData>(
			&BufferedByte, sizeof(BufferedByte), static_cast<EServerRawDataType>(0), 0, 99));
		const REL_RPCID_TYPE PendingId = QueueUnacknowledgedRPC();
		int32 CloseRequests = 0;
		int32 PortSends = 0;
		Runnable->ClientStartupFailureCloseForTests = [&](uint64, const FString&) { ++CloseRequests; };
		Runnable->ClientControlSendForTests = [&](EClientSendMessageType Type)
		{
			if (Type == Msg_Port) ++PortSends;
			return 1;
		};
		Runnable->FailToRequestHandshakeCount = MAX_int32;
		Runnable->ReconnectFailedSent = true;
		Runnable->ClientTryReconnectTime = FPlatformTime::Seconds() - 3600.0;
		const uint32 FailureGenerationBefore = Cache.ClientReconnectStateGeneration.Load();
		Cache.ClientReconnectFailureDeliveredGeneration = FailureGenerationBefore - 1;
		const uint32 ActiveGenerationBefore = Runnable->ClientSessionGeneration.Load();
		bool bSent = false;
		Runnable->ClientHandleReconnectWatchdog(false, bSent);
		TestEqual(TEXT("pending reliable RPC suppresses generic reconnect failure"), CloseRequests, 0);
		TestEqual(TEXT("pending reliable RPC does not send a port request"), PortSends, 0);
		TestEqual(TEXT("watchdog budget pauses during receipt drain"), Runnable->FailToRequestHandshakeCount, 0);
		TestFalse(TEXT("queued generic failure is invalidated"), Runnable->ReconnectFailedSent);
		TestTrue(TEXT("queued failure generation changes"), Cache.ClientReconnectStateGeneration.Load() > FailureGenerationBefore);
		TestEqual(TEXT("watchdog keeps the proven wire"), Runnable->ActiveWireSessionId.Load(), uint64(99));
		TestEqual(TEXT("watchdog keeps the active generation"), Runnable->ClientSessionGeneration.Load(), ActiveGenerationBefore);
		TestTrue(TEXT("watchdog keeps the bootstrap credential"), Runnable->ClientEndpointHandshakeState.HasBootstrapSecret());
		TestEqual(TEXT("watchdog keeps the receipt"), ReliableRPCs.NumPending(), 1);
		TestEqual(TEXT("watchdog does not clear buffered active-wire work"), Runnable->ReceivedRawDataList.Num(), 1);
		TestNotNull(TEXT("buffer payload remains owned"), Runnable->ReceivedRawDataList[0]->Data);
		TestEqual(TEXT("direct request also defers without a close"), Runnable->ClientRequestHelloFromServer(0), 0);
		TestEqual(TEXT("direct request retains active wire"), Runnable->ActiveWireSessionId.Load(), uint64(99));
		TestEqual(TEXT("direct request retains buffered work"), Runnable->ReceivedRawDataList.Num(), 1);
		TestEqual(TEXT("direct request does not close primary"), CloseRequests, 0);
		// A failure already shown by the UI keeps its recovery marker; only an
		// undelivered queued callback may be invalidated by this deferral.
		Runnable->ReconnectFailedSent = true;
		const uint32 DeliveredGeneration = Cache.ClientReconnectStateGeneration.Load();
		Cache.ClientReconnectFailureDeliveredGeneration = DeliveredGeneration;
		Runnable->ClientHandleReconnectWatchdog(false, bSent);
		TestTrue(TEXT("delivered failure retains its recovery marker"), Runnable->ReconnectFailedSent);
		TestEqual(TEXT("delivered failure generation is not invalidated"),
			Cache.ClientReconnectStateGeneration.Load(), DeliveredGeneration);
		Runnable->ReconnectFailedSent = false;

		// An ACK resolves the old receipt namespace. The next watchdog tick may
		// now retire the old wire and allocate a real port request.
		ReliableRPCs.Acknowledge(PendingId);
		Cache.ClientReceivedRawPacketTimeSeconds = static_cast<uint32>(FPlatformTime::Seconds());
		Runnable->ClientHandleReconnectWatchdog(false, bSent);
		TestEqual(TEXT("ACK drain permits one port request"), PortSends, 1);
		TestEqual(TEXT("rebind revokes the old wire only after ACK"), Runnable->ActiveWireSessionId.Load(), uint64(0));
		TestTrue(TEXT("rebind advances the endpoint generation"), Runnable->ClientSessionGeneration.Load() > ActiveGenerationBefore);
		TestEqual(TEXT("rebind clears buffered predecessor work"), Runnable->ReceivedRawDataList.Num(), 0);
		TestEqual(TEXT("ACK drain does not close the primary"), CloseRequests, 0);
		TsRepClientHandshakePolicy::FPortRequest Request;
		TestTrue(TEXT("ACK drain begins a fresh nonce-correlated request"),
			Runnable->ClientEndpointHandshakeState.BeginOrReusePortRequest(0, Request) ==
				TsRepClientHandshakePolicy::EBeginPortRequestResult::Retry);
	}

	ReliableRPCs.Reset();
	// A successor primary may publish its token before its typed socket init is
	// consumed. The predecessor socket and receipt must not fail the successor.
	{
		TStrongObjectPtr<UGameNetConnection> Predecessor(NewObject<UGameNetConnection>());
		TStrongObjectPtr<UGameNetConnection> Successor(NewObject<UGameNetConnection>());
		Predecessor->TsRepPrimarySessionToken = 200;
		Successor->TsRepPrimarySessionToken = 201;
		auto Runnable = MakeUnique<FTsRepRunnable>();
		Runnable->CachedThreadId = FPlatformTLS::GetCurrentThreadId();
		TestTrue(TEXT("predecessor primary begins"), Runnable->BeginClientPrimarySession(Predecessor.Get()));
		Runnable->ClientPlayerId.Store(42);
		Runnable->ActiveWireSessionId.Store(99);
		Runnable->ServerEndpoint = Endpoint;
		Runnable->ServerEndpointPrimarySessionToken = 200;
		Runnable->ClientSocketPrimarySessionToken = 200;
		Runnable->ClientEndpointHandshakeState.InstallBootstrapSecret(FGuid(1, 2, 3, 4));
		Runnable->ClientEndpointHandshakeState.OnSocketCreated();
		FString SocketError;
		Runnable->ClientSocket = TsRepSocket::CreateBound(
			FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
		if (!TestNotNull(TEXT("predecessor owns an isolated socket"), Runnable->ClientSocket))
		{
			AddError(SocketError);
			return false;
		}
		QueueUnacknowledgedRPC();
		int32 CloseRequests = 0;
		uint64 ClosedToken = 0;
		Runnable->ClientStartupFailureCloseForTests = [&](uint64 Token, const FString&)
		{
			++CloseRequests;
			ClosedToken = Token;
		};
		Runnable->FailToRequestHandshakeCount = MAX_int32;
		Runnable->ClientTryReconnectTime = FPlatformTime::Seconds() - 3600.0;
		const uint32 PredecessorFailureGeneration = Cache.ClientReconnectStateGeneration.Load();
		Cache.ClientReconnectFailureDeliveredGeneration = PredecessorFailureGeneration;
		const uint32 QueuedRecoveryGeneration =
			Cache.ClientReconnectStateGeneration.IncrementExchange() + 1;
		TestTrue(TEXT("predecessor recovery callback is valid before replacement"),
			TsRepClientStartupPolicy::CanDeliverReconnectRecovery(
				QueuedRecoveryGeneration, Cache.ClientReconnectStateGeneration.Load(),
				PredecessorFailureGeneration, Cache.ClientReconnectFailureDeliveredGeneration.Load(),
				200, Predecessor->TsRepPrimarySessionToken, false));
		TestFalse(TEXT("recovery cannot target a changed primary token"),
			TsRepClientStartupPolicy::CanDeliverReconnectRecovery(
				QueuedRecoveryGeneration, Cache.ClientReconnectStateGeneration.Load(),
				PredecessorFailureGeneration, Cache.ClientReconnectFailureDeliveredGeneration.Load(),
				200, 201, false));
		TestFalse(TEXT("recovery cannot target a closed primary"),
			TsRepClientStartupPolicy::CanDeliverReconnectRecovery(
				QueuedRecoveryGeneration, Cache.ClientReconnectStateGeneration.Load(),
				PredecessorFailureGeneration, Cache.ClientReconnectFailureDeliveredGeneration.Load(),
				200, 200, true));
		TestTrue(TEXT("successor primary begins before worker init"),
			Runnable->BeginClientPrimarySession(Successor.Get()));
		TestEqual(TEXT("successor token is current"), Runnable->ClientPrimarySessionToken, uint64(201));
		TestFalse(TEXT("queued predecessor recovery cannot fire into successor"),
			TsRepClientStartupPolicy::CanDeliverReconnectRecovery(
				QueuedRecoveryGeneration, Cache.ClientReconnectStateGeneration.Load(),
				PredecessorFailureGeneration, Cache.ClientReconnectFailureDeliveredGeneration.Load(),
				200, Predecessor->TsRepPrimarySessionToken, false));
		TestEqual(TEXT("predecessor socket still owns old token"), Runnable->ClientSocketPrimarySessionToken, uint64(200));
		TestEqual(TEXT("predecessor receipt survives until typed init"), ReliableRPCs.NumPending(), 1);
		bool bSent = false;
		Runnable->ClientHandleReconnectWatchdog(false, bSent);
		TestEqual(TEXT("stale socket cannot spend successor watchdog budget"), Runnable->FailToRequestHandshakeCount, 0);
		TestEqual(TEXT("stale socket watchdog cannot close successor"), CloseRequests, 0);
		TestEqual(TEXT("stale socket request cannot close successor"),
			Runnable->ClientRequestHelloFromServer(0), 0);
		TestEqual(TEXT("stale socket request retains predecessor receipt"), ReliableRPCs.NumPending(), 1);
		TestEqual(TEXT("stale socket request leaves successor active"), Runnable->ClientPrimarySessionToken, uint64(201));
		TestFalse(TEXT("stale socket request does not commit a startup failure"), Runnable->bIncompatibleKickCommitted);

		TestTrue(TEXT("successor installs its own bootstrap secret"),
			Runnable->InstallEndpointBootstrapSecret(FGuid(5, 6, 7, 8)));
		Runnable->SetClientPlayerId(43);
		Runnable->PushInitRouterSocket(Endpoint, 7777, Successor.Get());
		const FInitRouterSocketData* PendingInit = Runnable->PendingInitRouterSocketDataList.Pop();
		if (!TestNotNull(TEXT("successor typed init is queued"), PendingInit)) return false;
		Runnable->InitRouterSocket(PendingInit->Endpoint, PendingInit->DSPort,
			PendingInit->ClientSessionGeneration, PendingInit->PrimarySessionToken);
		delete PendingInit;
		TestNotNull(TEXT("successor typed init creates a socket"), Runnable->ClientSocket);
		TestEqual(TEXT("successor socket owns current primary"), Runnable->ClientSocketPrimarySessionToken, uint64(201));
		TestEqual(TEXT("successor endpoint owns current primary"), Runnable->ServerEndpointPrimarySessionToken, uint64(201));
		TestEqual(TEXT("predecessor receipt is retired only by typed replacement"), ReliableRPCs.NumPending(), 0);
		TestEqual(TEXT("typed replacement leaves successor open"), CloseRequests, 0);
		TestTrue(TEXT("typed replacement retains successor credential"),
			Runnable->ClientEndpointHandshakeState.HasBootstrapSecret());
		int32 PortSends = 0;
		Runnable->ClientControlSendForTests = [&](EClientSendMessageType Type)
		{
			if (Type == Msg_Port) ++PortSends;
			return 1;
		};
		Cache.ClientReceivedRawPacketTimeSeconds = static_cast<uint32>(FPlatformTime::Seconds());
		TestTrue(TEXT("successor can begin its own port request"),
			Runnable->ClientRequestHelloFromServer(0) > 0);
		TestEqual(TEXT("successor request sends once"), PortSends, 1);
		TestEqual(TEXT("successor remains open after request"), CloseRequests, 0);
		TestEqual(TEXT("no successor close was captured"), ClosedToken, uint64(0));
	}

	ReliableRPCs.Reset();
	// A challenged proof still refuses to change receipt namespace while an RPC
	// is pending, even if a future request path bypasses the watchdog guard.
	{
		auto Runnable = MakeUnique<FTsRepRunnable>();
		Runnable->ClientPrimarySessionToken = 101;
		// 模拟当前主连接已安装的端点，确保测试进入可靠 RPC 冲突分支。
		Runnable->ClientSocketPrimarySessionToken = 101;
		Runnable->ServerEndpointPrimarySessionToken = 101;
		Runnable->ClientPlayerId.Store(43);
		auto& Handshake = Runnable->ClientEndpointHandshakeState;
		Handshake.InstallBootstrapSecret(FGuid(5, 6, 7, 8));
		Handshake.OnSocketCreated();
		TsRepClientHandshakePolicy::FPortRequest Request;
		TestTrue(TEXT("proof fixture begins a fresh request"),
			Handshake.BeginOrReusePortRequest(77, Request) ==
				TsRepClientHandshakePolicy::EBeginPortRequestResult::Fresh);
		const FGuid Challenge(9, 10, 11, 12);
		uint64 SocketGeneration = 0;
		TestTrue(TEXT("proof fixture queues the matching challenge"),
			Handshake.TryQueueChallenge(77, Challenge, SocketGeneration));
		int32 CloseRequests = 0;
		uint64 ClosedToken = 0;
		FString CloseReason;
		Runnable->ClientStartupFailureCloseForTests = [&](uint64 Token, const FString& Reason)
		{
			++CloseRequests;
			ClosedToken = Token;
			CloseReason = Reason;
		};
		QueueUnacknowledgedRPC();
		TestEqual(TEXT("proof refuses to clear an outstanding reliable RPC"),
			Runnable->ClientResponseHelloToServer(0, 77, SocketGeneration, 0, Challenge), 0);
		TestEqual(TEXT("proof closes exactly one primary"), CloseRequests, 1);
		TestEqual(TEXT("proof closes its captured primary"), ClosedToken, uint64(101));
		TestEqual(TEXT("proof reports the reliable rebind conflict"), CloseReason,
			FString(TEXT("TsRep.ReliableRPCRebindPending")));
		TestFalse(TEXT("deferred proof close cannot reach a successor"),
			TsRepClientStartupPolicy::CanCloseFailedPrimary(ClosedToken, 102, false));
		TestFalse(TEXT("failed proof retires the credential"), Handshake.HasBootstrapSecret());
	}

	ReliableRPCs.Reset();
	// A same-primary destination replacement cannot safely drain on the old route.
	{
		auto Runnable = MakeUnique<FTsRepRunnable>();
		Runnable->CachedThreadId = FPlatformTLS::GetCurrentThreadId();
		Runnable->ClientPrimarySessionToken = 102;
		Runnable->ClientSocketPrimarySessionToken = 102;
		Runnable->ClientSessionGeneration.Store(7);
		Runnable->ClientPlayerId.Store(44);
		Runnable->ActiveWireSessionId.Store(55);
		FString SocketError;
		Runnable->ClientSocket = TsRepSocket::CreateBound(
			FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
		if (!TestNotNull(TEXT("same-primary replacement owns an isolated socket"), Runnable->ClientSocket))
		{
			AddError(SocketError);
			return false;
		}
		FTsRepEndpointKey Replacement;
		if (!TestTrue(TEXT("replacement endpoint fixture"),
			FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), 7778, Replacement, true))) return false;
		int32 CloseRequests = 0;
		uint64 ClosedToken = 0;
		FString CloseReason;
		Runnable->ClientStartupFailureCloseForTests = [&](uint64 Token, const FString& Reason)
		{
			++CloseRequests;
			ClosedToken = Token;
			CloseReason = Reason;
		};
		QueueUnacknowledgedRPC();
		Runnable->InitRouterSocket(Replacement, 7778, 7, 102);
		TestEqual(TEXT("same-primary snapshot closes exactly one primary"), CloseRequests, 1);
		TestEqual(TEXT("same-primary snapshot closes its captured primary"), ClosedToken, uint64(102));
		TestEqual(TEXT("same-primary snapshot reports reliable rebind conflict"), CloseReason,
			FString(TEXT("TsRep.ReliableRPCRebindPending")));
		TestNull(TEXT("same-primary failure destroys its old socket"), Runnable->ClientSocket);
		TestFalse(TEXT("same-primary failure cannot close successor"),
			TsRepClientStartupPolicy::CanCloseFailedPrimary(ClosedToken, 103, false));
	}

	ReliableRPCs.Reset();
	// Inbound silence does not stop byte-identical retries. Retry exhaustion,
	// rather than the watchdog, produces the terminal exact-primary close.
	{
		auto Runnable = MakeUnique<FTsRepRunnable>();
		Runnable->ClientPrimarySessionToken = 103;
		Runnable->ClientSocketPrimarySessionToken = 103;
		Runnable->ClientPlayerId.Store(45);
		Runnable->ActiveWireSessionId.Store(66);
		FString SocketError;
		Runnable->ClientSocket = TsRepSocket::CreateBound(
			FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
		if (!TestNotNull(TEXT("retry fixture owns an isolated socket"), Runnable->ClientSocket))
		{
			AddError(SocketError);
			return false;
		}
		int32 CloseRequests = 0;
		uint64 ClosedToken = 0;
		FString CloseReason;
		TArray<uint8> RetriedBytes;
		Runnable->ClientStartupFailureCloseForTests = [&](uint64 Token, const FString& Reason)
		{
			++CloseRequests;
			ClosedToken = Token;
			CloseReason = Reason;
		};
		Runnable->ClientReliableResendForTests = [&](const TArray<uint8>& Bytes)
		{
			RetriedBytes = Bytes;
			return 0;
		};
		Cache.ClientReceivedRawPacketTimeSeconds = 0;
		Cache.LocalClientPingMs = 0;
		GRPCAckedTimeoutSeconds = 0.0f;
		GRPCAckedTryCountMax = 1;
		QueueUnacknowledgedRPC();
		FPlatformProcess::Sleep(0.002f);
		Async(EAsyncExecution::ThreadPool, [&]() { Runnable->ClientHandlePendingAckedBuffer(); }).Wait();
		TestTrue(TEXT("inactivity still drains the original bytes"), RetriedBytes == Packet);
		TestEqual(TEXT("one retry retains its receipt"), ReliableRPCs.NumPending(), 1);
		TestEqual(TEXT("one retry does not close the primary"), CloseRequests, 0);
		FPlatformProcess::Sleep(0.002f);
		Async(EAsyncExecution::ThreadPool, [&]() { Runnable->ClientHandlePendingAckedBuffer(); }).Wait();
		TestEqual(TEXT("retry exhaustion closes once"), CloseRequests, 1);
		TestEqual(TEXT("retry exhaustion closes the captured primary"), ClosedToken, uint64(103));
		TestEqual(TEXT("retry exhaustion reports terminal failure"), CloseReason,
			FString(TEXT("TsRep.ReliableRPCFailure")));
		TestEqual(TEXT("terminal failure revokes the old wire"), Runnable->ActiveWireSessionId.Load(), uint64(0));
		TestFalse(TEXT("terminal close cannot reach a successor"),
			TsRepClientStartupPolicy::CanCloseFailedPrimary(ClosedToken, 104, false));
	}

	ReliableRPCs.Reset();
	// Simulate a receive batch that stops at its 64-datagram cap with the final
	// ACK next in the socket queue. The retry deadline is already due, but the
	// next receive tick must be allowed to commit that ACK before closing.
	{
		auto Runnable = MakeUnique<FTsRepRunnable>();
		Runnable->ClientPrimarySessionToken = 104;
		Runnable->ClientSocketPrimarySessionToken = 104;
		Runnable->ClientPlayerId.Store(46);
		Runnable->ActiveWireSessionId.Store(67);
		FString SocketError;
		Runnable->ClientSocket = TsRepSocket::CreateBound(
			FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
		if (!TestNotNull(TEXT("ACK-backlog fixture owns an isolated socket"), Runnable->ClientSocket))
		{
			AddError(SocketError);
			return false;
		}
		int32 CloseRequests = 0;
		int32 RetryCount = 0;
		TArray<uint8> RetriedBytes;
		Runnable->ClientStartupFailureCloseForTests = [&](uint64, const FString&) { ++CloseRequests; };
		Runnable->ClientReliableResendForTests = [&](const TArray<uint8>& Bytes)
		{
			++RetryCount;
			RetriedBytes = Bytes;
			return 0;
		};
		int32 QueuedDatagrams = TsRepClientReceiveDrainPolicy::DefaultPacketBudget + 1;
		Runnable->ClientReliableReceiveBacklogForTests = [&]() { return QueuedDatagrams > 0; };
		const REL_RPCID_TYPE PendingId = QueueUnacknowledgedRPC();
		FPlatformProcess::Sleep(0.002f);
		Async(EAsyncExecution::ThreadPool, [&]() { Runnable->ClientHandlePendingAckedBuffer(); }).Wait();
		TestEqual(TEXT("receive backlog does not delay the first timed-out retry"), RetryCount, 1);
		TestTrue(TEXT("backlog retry keeps the original payload"), RetriedBytes == Packet);
		TestFalse(TEXT("first retry leaves the session healthy"), ReliableRPCs.HasTerminalFailure());
		const int32 FirstBatch = TsRepClientReceiveDrainPolicy::DrainUntilEmptyOrBudget(
			TsRepClientReceiveDrainPolicy::DefaultPacketBudget, [&]()
			{
				if (QueuedDatagrams == 0) return false;
				--QueuedDatagrams;
				if (QueuedDatagrams == 0) ReliableRPCs.Acknowledge(PendingId);
				return true;
			});
		TestEqual(TEXT("first receive batch stops at the cap"), FirstBatch,
			TsRepClientReceiveDrainPolicy::DefaultPacketBudget);
		TestEqual(TEXT("ACK remains one datagram beyond the receive cap"), QueuedDatagrams, 1);
		FPlatformProcess::Sleep(0.002f);
		Async(EAsyncExecution::ThreadPool, [&]() { Runnable->ClientHandlePendingAckedBuffer(); }).Wait();
		TestEqual(TEXT("queued ACK prevents premature primary close"), CloseRequests, 0);
		TestFalse(TEXT("queued ACK does not latch terminal failure"), ReliableRPCs.HasTerminalFailure());
		TestEqual(TEXT("grace does not add retries past the ceiling"), RetryCount, 1);
		TsRepClientReceiveDrainPolicy::DrainUntilEmptyOrBudget(
			TsRepClientReceiveDrainPolicy::DefaultPacketBudget, [&]()
			{
				if (QueuedDatagrams == 0) return false;
				--QueuedDatagrams;
				if (QueuedDatagrams == 0) ReliableRPCs.Acknowledge(PendingId);
				return true;
			});
		Async(EAsyncExecution::ThreadPool, [&]() { Runnable->ClientHandlePendingAckedBuffer(); }).Wait();
		TestEqual(TEXT("next batch ACK keeps the primary open"), CloseRequests, 0);
		TestEqual(TEXT("next batch retires the reliable receipt"), ReliableRPCs.NumPending(), 0);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientIPv6GateStartupTest,
	"RepMultiThreads.IPv6.ClientWire.IPv6GateAndStartupCleanup",
	EAutomationTestFlags::ClientContext | EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FTsRepClientIPv6GateStartupTest::RunTest(const FString& Parameters)
{
	IConsoleVariable* IPv6Gate = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.EnableIPv6"));
	if (!TestNotNull(TEXT("IPv6 rollout switch registered"), IPv6Gate)) return false;
	const int32 SavedIPv6Gate = IPv6Gate->GetInt();
	const uint32 SavedSetByPriority = IPv6Gate->GetFlags() & ECVF_SetByMask;
	const FName GateTag(TEXT("RepMultiThreads.ClientIPv6GateStartup"));
	ON_SCOPE_EXIT
	{
		IPv6Gate->Unset(ECVF_SetByTemp, GateTag);
		TestEqual(TEXT("test restores IPv6 switch"), IPv6Gate->GetInt(), SavedIPv6Gate);
		TestEqual(TEXT("test restores console-variable priority"), IPv6Gate->GetFlags() & ECVF_SetByMask, SavedSetByPriority);
	};
	for (const int32 Enabled : {0, 1})
	{
		IPv6Gate->Set(Enabled, ECVF_SetByTemp, GateTag);
		TestEqual(TEXT("switch controls address-family enablement"), TsRepSocket::IsIPv6Enabled(), Enabled != 0);
		FTsRepWriter Bootstrap;
		TestTrue(TEXT("either gate value writes v3 bootstrap"), TsRepClientWire::WriteBootstrap(
			Bootstrap, TsRepClientWireTests::PlayerId, FGuid(1,2,3,4)));
		TsRepWireCompat::FEndpointBootstrapFrame ParsedBootstrap;
		TestTrue(TEXT("either gate value accepts v3 bootstrap"), TsRepWireCompat::ParseEndpointBootstrapFrame(
			Bootstrap.GetBuffer(), Bootstrap.GetDataSize(), ParsedBootstrap, 1) == TsRepWireCompat::EEndpointBootstrapFrameResult::Valid);
		TestEqual(TEXT("gate never changes opaque identity"), ParsedBootstrap.PlayerId, TsRepClientWireTests::PlayerId);
		TestEqual(TEXT("gate never changes wire revision"), ParsedBootstrap.ProtocolVersion, uint32(3));
		TestFalse(TEXT("gate never allows v2 with spoofed opaque bit"), TsRepWireCompat::IsCompatibleProtocol(
			2, TsRepWireCompat::TsRepAdvertisedFeatureBits, MAX_uint32));
		FTsRepWriter Port;
		TestTrue(TEXT("either gate value writes v3 port request"), TsRepClientWire::WriteControl(
			Port, TsRepClientWireTests::Header(0), Msg_Port, 49152, FNetworkGUID(), FGuid(), 99, FGuid(1,2,3,4)));
		TsRepWireCompat::FValidatedClientDatagram ParsedPort;
		TestTrue(TEXT("either gate value accepts v3 port request"), TsRepClientWireTests::Validate(Port, ParsedPort));
		TestEqual(TEXT("gate never removes mandatory v3 features"),
			ParsedPort.FeatureBits & TsRepWireCompat::TsRepRequiredFeatureBitsV3, TsRepWireCompat::TsRepRequiredFeatureBitsV3);
	}

	IPv6Gate->Set(0, ECVF_SetByTemp, GateTag);
	TUniquePtr<FTsRepRunnable> Runnable = MakeUnique<FTsRepRunnable>();
	Runnable->CachedThreadId = FPlatformTLS::GetCurrentThreadId();
	Runnable->ClientPrimarySessionToken = 102;
	FTsRepEndpointKey IPv4Endpoint;
	TestTrue(TEXT("IPv4 destination fixture"), FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), 7777, IPv4Endpoint, true));
	TestTrue(TEXT("disabled IPv6 gate still creates IPv4 secondary socket"), Runnable->ReCreateClientSocket(IPv4Endpoint, 102));
	Runnable->DestroyClientSocket();
	Runnable->ClientSessionGeneration.Store(10);
	Runnable->ClientPlayerId.Store(44);
	Runnable->ActiveWireSessionId.Store(102);
	Runnable->PendingWireSessionActivationId = 103;
	Runnable->PendingWireSessionActivationSocketGeneration = 1;
	Runnable->PendingWireSessionActivationGeneration = 10;
	Runnable->ClientEndpointHandshakeState.InstallBootstrapSecret(FGuid(1,2,3,4));
	Runnable->ClientEndpointHandshakeState.OnSocketCreated();
	TsRepClientHandshakePolicy::FPortRequest Request;
	Runnable->ClientEndpointHandshakeState.BeginOrReusePortRequest(102, Request);
	int32 FactoryAttempts = 0;
	Runnable->ClientSocketFactoryForTests = [&](const FName&, FString&) -> FSocket*
	{
		++FactoryAttempts;
		return nullptr;
	};
	int32 CloseRequests = 0;
	uint64 CapturedToken = 0;
	FString CapturedReason;
	Runnable->ClientStartupFailureCloseForTests = [&](uint64 Token, const FString& Reason)
	{
		++CloseRequests;
		CapturedToken = Token;
		CapturedReason = Reason;
	};
	FTsRepEndpointKey PrimaryEndpoint;
	TestTrue(TEXT("IPv6 primary endpoint fixture"), FTsRepEndpointKey::Parse(TEXT("2001:db8::8"), 7777, PrimaryEndpoint));
	AddExpectedError(TEXT("TsRep.IPv6Disabled: secondary startup rolled back"), EAutomationExpectedErrorFlags::Contains, 1);
	Runnable->InitRouterSocket(PrimaryEndpoint, 7777, 10, 102);
	TestEqual(TEXT("IPv6 gate rejects before socket creation"), FactoryAttempts, 0);
	TestEqual(TEXT("IPv6 gate schedules exactly one primary close"), CloseRequests, 1);
	TestEqual(TEXT("IPv6 gate captures the failed primary"), CapturedToken, uint64(102));
	TestEqual(TEXT("IPv6 gate delivers explicit failure reason"), CapturedReason, FString(TEXT("TsRep.IPv6Disabled")));
	TestFalse(TEXT("IPv6 gate cannot close a reconnected successor"), TsRepClientStartupPolicy::CanCloseFailedPrimary(CapturedToken, 103, false));
	TestNull(TEXT("IPv6 gate leaves no socket"), Runnable->ClientSocket);
	TestFalse(TEXT("IPv6 gate clears credential"), Runnable->ClientEndpointHandshakeState.HasBootstrapSecret());
	TestFalse(TEXT("IPv6 gate clears handshake readiness"), Runnable->ClientEndpointHandshakeState.IsSocketActive());
	TestEqual(TEXT("IPv6 gate clears player identity"), Runnable->ClientPlayerId.Load(), PLAYER_UNIQUE_TYPE(0));
	TestEqual(TEXT("IPv6 gate clears active session"), Runnable->ActiveWireSessionId.Load(), uint64(0));
	TestEqual(TEXT("IPv6 gate clears pending activation"), Runnable->PendingWireSessionActivationId, uint64(0));
	TestTrue(TEXT("IPv6 gate invalidates queued snapshots"), Runnable->ClientSessionGeneration.Load() > 10);
	TestTrue(TEXT("IPv6 gate blocks delayed handshake work"), Runnable->bIncompatibleKickCommitted);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientPrimaryPortOwnershipTest,
	"RepMultiThreads.IPv6.ClientWire.PrimaryPortOwnership",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientPrimaryPortOwnershipTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UGameNetConnection> Predecessor(NewObject<UGameNetConnection>());
	TStrongObjectPtr<UGameNetConnection> Successor(NewObject<UGameNetConnection>());
	Predecessor->CachedURL.Host = TEXT("old.example.invalid");
	Predecessor->CachedURL.Port = 17777;
	Successor->CachedURL.Host = TEXT("new.example.invalid");
	Successor->CachedURL.Port = 27777;
	FTsRepEndpointKey Unresolved;
	TestFalse(TEXT("hostname intentionally cannot take early numeric init"), FTsRepEndpointKey::Parse(
		Successor->CachedURL.Host, 49152, Unresolved, true));
	TestEqual(TEXT("hostname bootstrap already owns the DS port before worker init"),
		Successor->GetTsRepPrimaryDSPort(), uint16(27777));
	TestEqual(TEXT("successor does not overwrite predecessor port ownership"),
		Predecessor->GetTsRepPrimaryDSPort(), uint16(17777));
	FTsRepWriter Challenge;
	Challenge << TsRepWireCompat::EndpointChallengeMagic;
	Challenge << TsRepWireCompat::EndpointChallengeVersion;
	Challenge << uint16(27777) << uint16(49152) << uint8(17) << uint64(99) << FGuid(1,2,3,4);
	TsRepWireCompat::FEndpointChallengeFrame Frame;
	TestTrue(TEXT("resolved hostname accepts its own DS challenge without worker cache"),
		TsRepWireCompat::ParseEndpointChallengeFrame(Challenge.GetBuffer(), Challenge.GetDataSize(),
			Successor->GetTsRepPrimaryDSPort(), Frame) == TsRepWireCompat::EEndpointChallengeFrameResult::Valid);
	TestTrue(TEXT("predecessor cannot consume successor DS challenge"),
		TsRepWireCompat::ParseEndpointChallengeFrame(Challenge.GetBuffer(), Challenge.GetDataSize(),
			Predecessor->GetTsRepPrimaryDSPort(), Frame) == TsRepWireCompat::EEndpointChallengeFrameResult::Malformed);
	for (const int32 InvalidPort : {-1, 0, 65536, 131071})
	{
		Successor->CachedURL.Port = InvalidPort;
		TestEqual(TEXT("invalid primary URL port cannot narrow into a valid DS port"),
			Successor->GetTsRepPrimaryDSPort(), uint16(0));
	}
	Successor->CachedURL.Host = TEXT("fe80::1%7");
	Successor->CachedURL.Port = 65535;
	TestEqual(TEXT("scoped literal has the same primary-owned port semantics"),
		Successor->GetTsRepPrimaryDSPort(), uint16(65535));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientDatagramLossRecoveryTest,
	"RepMultiThreads.IPv6.ClientWire.DatagramLossRecovery",
	EAutomationTestFlags::ClientContext | EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FTsRepClientDatagramLossRecoveryTest::RunTest(const FString& Parameters)
{
	TUniquePtr<FTsRepRunnable> Runnable = MakeUnique<FTsRepRunnable>();
	Runnable->CachedThreadId = FPlatformTLS::GetCurrentThreadId();
	Runnable->ClientSocket = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536);
	if (!TestNotNull(TEXT("isolated receiving socket"), Runnable->ClientSocket)) return false;
	ON_SCOPE_EXIT { Runnable->DestroyClientSocket(); };
	Runnable->ActiveWireSessionId.Store(TsRepClientWireTests::Session);
	Runnable->ClientSessionGeneration.Store(7);
	FPacketIDManager PacketManager;
	FPacketProcessResult LastReceipt;
	uint16 CachedPacketID = 0;
	int32 ReceiptCount = 0;
	int32 DividedReceiptCount = 0;
	Runnable->ClientPacketCommitForTests = [&](uint16 DividedID, uint16 PacketID, uint16, EServerRawDataType)
	{
		if (DividedID != 0) { ++DividedReceiptCount; return; }
		LastReceipt = PacketManager.ProcessPacket(PacketID, CachedPacketID, 100.0 + ++ReceiptCount);
		if (LastReceipt.bShouldUpdateCachedID) CachedPacketID = LastReceipt.NewCachedID;
	};
	TArray<TSharedPtr<FClientSideObjData>> Objects;
	TArray<TSharedPtr<FClientSideRawData>> RPCs;
	uint32 AcceptedGeneration = 0;
	auto Receive = [&](uint16 PacketID, bool bReplay = false, uint16 DividedID = 0)
	{
		const EServerRawDataType Type = DividedID == 0
			? EServerRawDataType::DataType_RPC_ObjNetMulticast_Reliable
			: EServerRawDataType::DataType_RPC_ObjNetMulticast;
		FNetworkGUID ActorGUID; ActorGUID.ObjectId = 127;
		uint32 Argument = PacketID;
		const TArray<uint8> Payload = FTsRepRPCArchive::GenerateRPCDataBuffer(Type, ActorGUID, 1, &Argument, sizeof(Argument));
		FTsRepWriter_BunchData Datagram;
		Datagram.SerializePacketHeader(TsRepClientWireTests::Session, 0, false);
		Datagram.SerializeBunchHeader(Type, static_cast<uint16>(Payload.Num()), PacketID);
		Datagram.CopyFrom(Payload.GetData(), Payload.Num());
		return Runnable->ClientReceivePacketData(static_cast<int32>(Datagram.GetDataSize()), Datagram.GetBuffer(),
			Objects, RPCs, bReplay, false, DividedID, &AcceptedGeneration);
	};
	TestTrue(TEXT("first reliable packet received"), Receive(1));
	TestTrue(TEXT("second reliable packet received"), Receive(2));
	TestEqual(TEXT("initial receipt watermark"), CachedPacketID, uint16(2));
	Runnable->DebugExecMap.Add(EServerExecCmdType::Exec_NetLoss, {TEXT("100"), 100.0, false});
	TestFalse(TEXT("100 percent loss drops the actual datagram"), Receive(3));
	TestEqual(TEXT("dropped datagram publishes no RPC"), RPCs.Num(), 2);
	TestEqual(TEXT("dropped datagram never commits a receipt"), ReceiptCount, 2);
	TestEqual(TEXT("dropped datagram leaves receipt watermark unchanged"), CachedPacketID, uint16(2));
	TestEqual(TEXT("dropped datagram publishes no accepted epoch"), AcceptedGeneration, uint32(0));
	Runnable->DebugExecMap.Remove(EServerExecCmdType::Exec_NetLoss);
	TestTrue(TEXT("later packet exposes the lost datagram"), Receive(4));
	TestTrue(TEXT("real reliability detector requests retransmission"), LastReceipt.bShouldSendMissingReport);
	TestEqual(TEXT("retransmission request identifies the dropped packet"), LastReceipt.MissingPacketID, uint16(3));
	PacketManager.MarkMissingReportSent(3, 103.0);
	TestTrue(TEXT("retransmitted reliable datagram is accepted"), Receive(3));
	TestEqual(TEXT("retransmission publishes the missing RPC"), RPCs.Num(), 4);
	TestEqual(TEXT("retransmission advances the blocked watermark"), CachedPacketID, uint16(3));
	TestEqual(TEXT("real loss accounting credits recovered packet"), LastReceipt.RecoveredSlots, uint32(1));
	TestEqual(TEXT("accepted datagram reports its current epoch"), AcceptedGeneration, uint32(7));

	Runnable->DebugExecMap.Add(EServerExecCmdType::Exec_DownloadLoss100, {TEXT("true"), 0.0, true});
	TestFalse(TEXT("download loss also precedes receipt publication"), Receive(5));
	TestEqual(TEXT("download loss does not acknowledge a lost datagram"), ReceiptCount, 4);
	TestTrue(TEXT("replay is not subjected to live socket loss"), Receive(5, true));
	TestEqual(TEXT("replay cannot affect live receipt state"), ReceiptCount, 4);
	TestTrue(TEXT("already assembled buffer is not dropped a second time"), Receive(0, false, 9));
	TestEqual(TEXT("assembled buffer commits its outer receipt once"), DividedReceiptCount, 1);
	TestEqual(TEXT("unreliable assembled payload has no reliable receipt"), ReceiptCount, 4);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientLostProofProductionRetryTest,
	"RepMultiThreads.IPv6.ClientWire.LostProofProductionRetry",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientLostProofProductionRetryTest::RunTest(const FString&)
{
	FTsRepCache& Cache = FTsRep::Cache();
	const double SavedHeartbeat = Cache.ClientGameThreadHeartbeatSeconds.Load();
	// 此用例推进合成时间测试远端静默，本地线程停顿由单独用例覆盖。
	Cache.ClientGameThreadHeartbeatSeconds.Store(0.0);
	ON_SCOPE_EXIT { Cache.ClientGameThreadHeartbeatSeconds.Store(SavedHeartbeat); };
	FTsRepReliableRpcTracker& ReliableRPCs = Cache.ReliableRPCs;
	const uint32 SavedReceiveTime = Cache.ClientReceivedRawPacketTimeSeconds.Load();
	const uint16 SavedDSPort = Cache.ServerDSPort;
	ReliableRPCs.Reset();
	ON_SCOPE_EXIT
	{
		ReliableRPCs.Reset();
		Cache.ClientReceivedRawPacketTimeSeconds = SavedReceiveTime;
		Cache.ServerDSPort = SavedDSPort;
	};
	FTsRepEndpointKey Endpoint;
	if (!TestTrue(TEXT("proof retry destination fixture"),
		FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), 7777, Endpoint, true))) return false;
	ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!TestNotNull(TEXT("proof retry socket subsystem"), SocketSubsystem)) return false;
	auto Runnable = MakeUnique<FTsRepRunnable>();
	Runnable->CachedThreadId = FPlatformTLS::GetCurrentThreadId();
	Runnable->ClientPrimarySessionToken = 101;
	Runnable->ClientSocketPrimarySessionToken = 101;
	Runnable->ServerEndpointPrimarySessionToken = 101;
	Runnable->ClientSessionGeneration.Store(7);
	Runnable->ClientPlayerId.Store(42);
	Runnable->ActiveWireSessionId.Store(91);
	Runnable->ServerEndpoint = Endpoint;
	Runnable->ServerPort.Store(7777);
	Cache.ServerDSPort = 7777;
	Runnable->RemoteServerAddress = Endpoint.ToInternetAddr(SocketSubsystem);
	if (!TestTrue(TEXT("proof retry typed destination"),
		Runnable->RemoteServerAddress.IsValid())) return false;
	Runnable->RemoteServerAddress->SetPort(TS_REP_ROUTER_PORT);
	FString SocketError;
	Runnable->ClientSocket = TsRepSocket::CreateBound(
		FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
	if (!TestNotNull(TEXT("proof retry owns isolated secondary socket"), Runnable->ClientSocket))
	{
		AddError(SocketError);
		return false;
	}
	auto& Handshake = Runnable->ClientEndpointHandshakeState;
	TestTrue(TEXT("proof retry credential installed"),
		Handshake.InstallBootstrapSecret(FGuid(1, 2, 3, 4)));
	const uint64 SocketGeneration = Handshake.OnSocketCreated();
	TsRepClientHandshakePolicy::FPortRequest Request;
	TestTrue(TEXT("proof retry request allocated"),
		Handshake.BeginOrReusePortRequest(91, Request) ==
			TsRepClientHandshakePolicy::EBeginPortRequestResult::Fresh);
	const FGuid Challenge(5, 6, 7, 8);
	uint64 QueuedSocket = 0;
	TestTrue(TEXT("proof retry challenge queued"),
		Handshake.TryQueueChallenge(91, Challenge, QueuedSocket));
	const double FirstSentAt = FPlatformTime::Seconds() - 1.5;
	TestTrue(TEXT("local proof send stays tentative"),
		Handshake.CompleteProof(91, SocketGeneration, Challenge, true, FirstSentAt));
	const TArray<uint8> RPCPacket{1, 2, 3};
	const REL_RPCID_TYPE RPCId = ReliableRPCs.AllocateId();
	TestTrue(TEXT("proof retry receipt id allocated"), RPCId != 0);
	ReliableRPCs.Track(RPCId, RPCPacket);
	const uint8 BufferedByte = 0x5a;
	Runnable->ReceivedRawDataList.Add(MakeShared<FClientSideRawData>(
		&BufferedByte, sizeof(BufferedByte), static_cast<EServerRawDataType>(0), 0, 91));
	int32 ProofSends = 0;
	int32 PortSends = 0;
	int32 CloseRequests = 0;
	uint64 ClosedToken = 0;
	FString CloseReason;
	Runnable->ClientControlSendForTests = [&](const EClientSendMessageType Type)
	{
		if (Type == Msg_HandShake) ++ProofSends;
		if (Type == Msg_Port) ++PortSends;
		return 1;
	};
	Runnable->ClientStartupFailureCloseForTests = [&](const uint64 Token, const FString& Reason)
	{
		++CloseRequests;
		ClosedToken = Token;
		CloseReason = Reason;
	};
	// A silent route makes the normal data-send age guard stale. The proof itself
	// must still be sendable under its exact primary/socket identity.
	Cache.ClientReceivedRawPacketTimeSeconds = 0;
	bool bSent = false;
	TestTrue(TEXT("production retry keeps primary open"),
		Runnable->ClientTickUnconfirmedProof(FirstSentAt + 1.0, bSent));
	TestTrue(TEXT("production retry reports a send"), bSent);
	TestEqual(TEXT("exact proof resent once"), ProofSends, 1);
	TestEqual(TEXT("proof retry sends no new port request"), PortSends, 0);
	TestEqual(TEXT("proof retry preserves wire"), Runnable->ActiveWireSessionId.Load(), uint64(91));
	TestEqual(TEXT("proof retry preserves session generation"), Runnable->ClientSessionGeneration.Load(), uint32(7));
	TestEqual(TEXT("proof retry preserves outstanding receipt"), ReliableRPCs.NumPending(), 1);
	TestEqual(TEXT("proof retry preserves queued receive work"), Runnable->ReceivedRawDataList.Num(), 1);
	TestEqual(TEXT("proof retry does not close primary"), CloseRequests, 0);
	TestEqual(TEXT("generic request cannot revoke tentative proof"),
		Runnable->ClientRequestHelloFromServer(0), 0);
	TestEqual(TEXT("generic request leaves receipt intact"), ReliableRPCs.NumPending(), 1);
	Runnable->ClientPrimarySessionToken = 102;
	bSent = false;
	TestTrue(TEXT("stale primary proof tick is suppressed"),
		Runnable->ClientTickUnconfirmedProof(FirstSentAt + 2.0, bSent));
	TestFalse(TEXT("stale primary proof tick sends nothing"), bSent);
	TestEqual(TEXT("stale primary cannot spend proof budget"), ProofSends, 1);
	TestEqual(TEXT("stale primary cannot close successor"), CloseRequests, 0);
	Runnable->ClientPrimarySessionToken = 101;
	for (uint32 Attempt = 2; Attempt <= TsRepClientHandshakePolicy::MaxProofRetries; ++Attempt)
	{
		bSent = false;
		TestTrue(TEXT("production exact retry before ceiling"),
			Runnable->ClientTickUnconfirmedProof(FirstSentAt + Attempt, bSent));
		TestTrue(TEXT("production retry sends proof"), bSent);
	}
	TestEqual(TEXT("bounded production proof send count"), ProofSends,
		static_cast<int32>(TsRepClientHandshakePolicy::MaxProofRetries));
	// Reaching the secondary retry ceiling while the primary is still receiving traffic is a
	// confirmation delay, not proof that the whole connection failed. The exact proof remains
	// pending and its bounded retry budget is restarted without closing the primary.
	const double PrimaryAliveTerminalTime =
		FirstSentAt + TsRepClientHandshakePolicy::MaxProofRetries + 1.0;
	Cache.ClientReceivedRawPacketTimeSeconds = static_cast<uint32>(PrimaryAliveTerminalTime);
	bSent = false;
	TestTrue(TEXT("healthy primary prevents false proof failure"),
		Runnable->ClientTickUnconfirmedProof(PrimaryAliveTerminalTime, bSent));
	TestFalse(TEXT("healthy primary deferral does not send during the reset tick"), bSent);
	TestEqual(TEXT("healthy primary deferral does not close"), CloseRequests, 0);
	TestTrue(TEXT("healthy primary deferral retains the proof"), Handshake.HasUnconfirmedProof());

	// Once primary traffic is stale, the original bounded failure remains effective.
	Cache.ClientReceivedRawPacketTimeSeconds = 0;
	for (uint32 Attempt = 1; Attempt <= TsRepClientHandshakePolicy::MaxProofRetries; ++Attempt)
	{
		bSent = false;
		TestTrue(TEXT("stale primary starts a fresh bounded proof budget"),
			Runnable->ClientTickUnconfirmedProof(PrimaryAliveTerminalTime + Attempt, bSent));
		TestTrue(TEXT("stale primary retry sends proof"), bSent);
	}
	AddExpectedError(TEXT("TsRep.EndpointProofUnconfirmed: secondary startup rolled back"),
		EAutomationExpectedErrorFlags::Contains, 1);
	bSent = false;
	TestFalse(TEXT("exhausted proof fails exact primary"),
		Runnable->ClientTickUnconfirmedProof(
			PrimaryAliveTerminalTime + TsRepClientHandshakePolicy::MaxProofRetries + 1.0, bSent));
	TestEqual(TEXT("terminal failure closes once"), CloseRequests, 1);
	TestEqual(TEXT("terminal failure captures original primary"), ClosedToken, uint64(101));
	TestEqual(TEXT("terminal failure has explicit reason"), CloseReason,
		FString(TEXT("TsRep.EndpointProofUnconfirmed")));
	TestFalse(TEXT("old terminal callback cannot close successor"),
		TsRepClientStartupPolicy::CanCloseFailedPrimary(ClosedToken, 102, false));
	TestFalse(TEXT("terminal failure leaves no unconfirmed proof"), Handshake.HasUnconfirmedProof());
	TestEqual(TEXT("terminal failure retires receipt deliberately"), ReliableRPCs.NumPending(), 0);
	// A proof sent while its game-thread wire activation is queued still retries
	// under the pending nonce. Losing that activation cannot leave the watchdog
	// stuck forever with neither an active wire nor a usable port request.
	{
		auto PendingRunnable = MakeUnique<FTsRepRunnable>();
		PendingRunnable->CachedThreadId = FPlatformTLS::GetCurrentThreadId();
		PendingRunnable->ClientPrimarySessionToken = 202;
		PendingRunnable->ClientSocketPrimarySessionToken = 202;
		PendingRunnable->ServerEndpointPrimarySessionToken = 202;
		PendingRunnable->ClientSessionGeneration.Store(11);
		PendingRunnable->ClientPlayerId.Store(42);
		PendingRunnable->ServerEndpoint = Endpoint;
		PendingRunnable->ServerPort.Store(7777);
		PendingRunnable->RemoteServerAddress = Endpoint.ToInternetAddr(SocketSubsystem);
		PendingRunnable->RemoteServerAddress->SetPort(TS_REP_ROUTER_PORT);
		PendingRunnable->ClientSocket = TsRepSocket::CreateBound(
			FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
		if (!TestNotNull(TEXT("pending activation owns isolated socket"),
			PendingRunnable->ClientSocket)) return false;
		auto& PendingHandshake = PendingRunnable->ClientEndpointHandshakeState;
		PendingHandshake.InstallBootstrapSecret(FGuid(10, 20, 30, 40));
		const uint64 PendingSocket = PendingHandshake.OnSocketCreated();
		TestTrue(TEXT("pending activation allocates request"),
			PendingHandshake.BeginOrReusePortRequest(292, Request) ==
				TsRepClientHandshakePolicy::EBeginPortRequestResult::Fresh);
		TestTrue(TEXT("pending activation queues exact challenge"),
			PendingHandshake.TryQueueChallenge(292, Challenge, QueuedSocket));
		const double PendingFirstSentAt = FPlatformTime::Seconds() - 1.5;
		TestTrue(TEXT("pending activation retains proof"),
			PendingHandshake.CompleteProof(292, PendingSocket, Challenge, true, PendingFirstSentAt));
		PendingRunnable->PendingWireSessionActivationId = 292;
		PendingRunnable->PendingWireSessionActivationSocketGeneration = PendingSocket;
		PendingRunnable->PendingWireSessionActivationGeneration = 11;
		int32 PendingProofSends = 0;
		int32 PendingCloseRequests = 0;
		FString PendingCloseReason;
		PendingRunnable->ClientControlSendForTests = [&](const EClientSendMessageType Type)
		{
			if (Type == Msg_HandShake) ++PendingProofSends;
			return 1;
		};
		PendingRunnable->ClientStartupFailureCloseForTests = [&](uint64, const FString& Reason)
		{
			++PendingCloseRequests;
			PendingCloseReason = Reason;
		};
		bSent = false;
		TestTrue(TEXT("pending game-thread activation may retry exact proof"),
			PendingRunnable->ClientTickUnconfirmedProof(PendingFirstSentAt + 1.0, bSent));
		TestEqual(TEXT("pending activation sends one proof"), PendingProofSends, 1);
		TestEqual(TEXT("pending activation leaves wire unpublished"),
			PendingRunnable->ActiveWireSessionId.Load(), uint64(0));
		TestEqual(TEXT("pending activation retains same nonce"),
			PendingRunnable->PendingWireSessionActivationId, uint64(292));
		TestEqual(TEXT("pending activation leaves primary open"), PendingCloseRequests, 0);
		PendingRunnable->PendingWireSessionActivationId = 0;
		AddExpectedError(TEXT("TsRep.EndpointProofActivationLost: secondary startup rolled back"),
			EAutomationExpectedErrorFlags::Contains, 1);
		bSent = false;
		TestFalse(TEXT("lost activation fails rather than hanging"),
			PendingRunnable->ClientTickUnconfirmedProof(PendingFirstSentAt + 2.0, bSent));
		TestEqual(TEXT("lost activation closes exactly its primary"), PendingCloseRequests, 1);
		TestEqual(TEXT("lost activation reports exact reason"), PendingCloseReason,
			FString(TEXT("TsRep.EndpointProofActivationLost")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientBufferedEndpointChallengeTest,
	"RepMultiThreads.IPv6.ClientWire.BufferedEndpointChallenge",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientBufferedEndpointChallengeTest::RunTest(const FString&)
{
	FTsRepCache& Cache = FTsRep::Cache();
	FTsRepReliableRpcTracker& ReliableRPCs = Cache.ReliableRPCs;
	const uint16 SavedDSPort = Cache.ServerDSPort;
	ReliableRPCs.Reset();
	ON_SCOPE_EXIT
	{
		ReliableRPCs.Reset();
		Cache.ServerDSPort = SavedDSPort;
	};
	FTsRepEndpointKey Endpoint;
	if (!TestTrue(TEXT("challenge fixture endpoint"),
		FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), 7777, Endpoint, true))) return false;
	ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!TestNotNull(TEXT("challenge fixture socket subsystem"), SocketSubsystem)) return false;
	auto Runnable = MakeUnique<FTsRepRunnable>();
	Runnable->CachedThreadId = FPlatformTLS::GetCurrentThreadId();
	Runnable->ClientPrimarySessionToken = 101;
	Runnable->ClientSocketPrimarySessionToken = 101;
	Runnable->ServerEndpointPrimarySessionToken = 101;
	Runnable->ClientSessionGeneration.Store(7);
	Runnable->ClientPlayerId.Store(42);
	Runnable->ActiveWireSessionId.Store(91);
	Runnable->ServerEndpoint = Endpoint;
	Runnable->ServerPort.Store(7777);
	Cache.ServerDSPort = 7777;
	Runnable->RemoteServerAddress = Endpoint.ToInternetAddr(SocketSubsystem);
	if (!TestTrue(TEXT("challenge fixture typed destination"),
		Runnable->RemoteServerAddress.IsValid())) return false;
	Runnable->RemoteServerAddress->SetPort(TS_REP_ROUTER_PORT);
	FString SocketError;
	Runnable->ClientSocket = TsRepSocket::CreateBound(
		FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
	if (!TestNotNull(TEXT("challenge fixture secondary socket"), Runnable->ClientSocket))
	{
		AddError(SocketError);
		return false;
	}
	auto& Handshake = Runnable->ClientEndpointHandshakeState;
	Handshake.InstallBootstrapSecret(FGuid(1, 2, 3, 4));
	const uint64 SocketGeneration = Handshake.OnSocketCreated();
	TsRepClientHandshakePolicy::FPortRequest Request;
	TestTrue(TEXT("challenge fixture opens matching nonce"),
		Handshake.BeginOrReusePortRequest(91, Request) ==
			TsRepClientHandshakePolicy::EBeginPortRequestResult::Fresh);
	const FGuid ExpiredChallenge(5, 6, 7, 8);
	const FGuid LatestChallenge(9, 10, 11, 12);
	uint64 QueuedSocket = 0;
	TestTrue(TEXT("expired proof was sent before the primary backlog drained"),
		Handshake.TryQueueChallenge(91, ExpiredChallenge, QueuedSocket));
	TestTrue(TEXT("expired proof remains unconfirmed"),
		Handshake.CompleteProof(91, SocketGeneration, ExpiredChallenge, true,
			FPlatformTime::Seconds() - 1.0));
	const uint8 BufferedByte = 0x5a;
	Runnable->ReceivedRawDataList.Add(MakeShared<FClientSideRawData>(
		&BufferedByte, sizeof(BufferedByte), static_cast<EServerRawDataType>(0), 0, 91));
	int32 ProofSends = 0;
	int32 CloseRequests = 0;
	Runnable->ClientControlSendForTests = [&](const EClientSendMessageType Type)
	{
		if (Type == Msg_HandShake) ++ProofSends;
		return 1;
	};
	Runnable->ClientStartupFailureCloseForTests = [&](uint64, const FString&)
	{
		++CloseRequests;
	};
	const TArray<uint8> RPCPacket{1, 2, 3};
	const REL_RPCID_TYPE PendingId = ReliableRPCs.AllocateId();
	ReliableRPCs.Track(PendingId, RPCPacket);
	Runnable->HandleHelloFromServer(0, 91, 0, LatestChallenge);
	Runnable->ClientHandlePendingData();
	TestEqual(TEXT("reliable receipt blocks a fresh server publication"), ProofSends, 0);
	TestEqual(TEXT("blocked refresh preserves reliable receipt"), ReliableRPCs.NumPending(), 1);
	TestEqual(TEXT("blocked refresh preserves active wire"), Runnable->ActiveWireSessionId.Load(), uint64(91));
	TestEqual(TEXT("blocked refresh preserves buffered receive"), Runnable->ReceivedRawDataList.Num(), 1);
	TestEqual(TEXT("blocked refresh does not close the primary"), CloseRequests, 0);
	ReliableRPCs.Acknowledge(PendingId);
	Runnable->HandleHelloFromServer(0, 91, 0, LatestChallenge);
	Runnable->ClientHandlePendingData();
	TestEqual(TEXT("latest primary challenge is proved once"), ProofSends, 1);
	TestEqual(TEXT("new proof revokes prior active wire"), Runnable->ActiveWireSessionId.Load(), uint64(0));
	TestEqual(TEXT("new proof clears predecessor receive work"), Runnable->ReceivedRawDataList.Num(), 0);
	TestTrue(TEXT("new proof advances receive generation"), Runnable->ClientSessionGeneration.Load() > uint32(7));
	TestEqual(TEXT("new proof schedules the same nonce for activation"),
		Runnable->PendingWireSessionActivationId, uint64(91));
	TestEqual(TEXT("new proof keeps exact socket generation"),
		Runnable->PendingWireSessionActivationSocketGeneration, SocketGeneration);
	TestEqual(TEXT("new proof preserves primary"), CloseRequests, 0);
	TsRepClientHandshakePolicy::FProofRetry Retry;
	TestTrue(TEXT("new proof retries the latest challenge"),
		Handshake.BeginProofRetry(91, FPlatformTime::Seconds() + 2.0, Retry) ==
			TsRepClientHandshakePolicy::EProofRetryResult::Retry);
	TestTrue(TEXT("proof retry uses latest challenge"), Retry.Challenge == LatestChallenge);
	return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepObjResyncProductionTest,
	"RepMultiThreads.Reliability.ObjResync.ProductionWireRouteAndOrdering",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepObjResyncProductionTest::RunTest(const FString&)
{
	IConsoleVariable* ClientEnabled = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.ClientObjResyncRequestEnabled"));
	IConsoleVariable* ServerEnabled = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.ServerObjResyncRequestEnabled"));
	IConsoleVariable* CRCEnabled = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.PacketCRC.Validate"));
	const int32 OldClient = ClientEnabled->GetInt(), OldServer = ServerEnabled->GetInt(), OldCRC = CRCEnabled->GetInt();
	ClientEnabled->Set(1, ECVF_SetByCode); ServerEnabled->Set(1, ECVF_SetByCode); CRCEnabled->Set(1, ECVF_SetByCode);
	ON_SCOPE_EXIT { ClientEnabled->Set(OldClient, ECVF_SetByCode); ServerEnabled->Set(OldServer, ECVF_SetByCode); CRCEnabled->Set(OldCRC, ECVF_SetByCode); };
	FTsRepCache& Cache = FTsRep::Cache();
	const uint16 OldDSPort = Cache.ServerDSPort;
	const uint32 OldReceive = Cache.ClientReceivedRawPacketTimeSeconds.Load();
	Cache.ServerDSPort = 7777;
	Cache.ClientReceivedRawPacketTimeSeconds = uint32(FPlatformTime::Seconds());
	ON_SCOPE_EXIT { Cache.ServerDSPort = OldDSPort; Cache.ClientReceivedRawPacketTimeSeconds = OldReceive; };
	const FGuid Unique = FGuid::NewGuid();
	const uint64 Player = (uint64(Unique.A) << 32) | Unique.B;
	const uint64 Primary = 105, Generation = 3, Wire = 991;
	FTsRepEndpointKey Endpoint;
	FTsRepEndpointKey::Parse(TEXT("192.0.2.199"), 54321, Endpoint);
	TestTrue(TEXT("fixture primary registered"), Cache.RegisterPrimarySession(Player, Primary, FGuid(1, 2, 3, 4)));
	TestTrue(TEXT("fixture active wire installed"), Cache.TryPublishEndpointRoute(Player, Primary, Generation, Wire));
	auto& Clients = FServerBroadcastClientsData::Get();
	TestTrue(TEXT("fixture route installed on receive thread"), Clients.Add(Player, 1, Endpoint, Generation, Primary));
	ON_SCOPE_EXIT { Clients.Destroy(Player, Generation, Primary); Cache.BeginPrimarySessionCleanup(Player, Primary); };
	const auto Receipts = Clients.ServerBroadcastClients[Player]->ReliableRPCReceipts;
	using EAdmission = FTsRepReliableRpcReceiver::EAdmission;
	int32 Executed = 0;
	TestTrue(TEXT("later C2S RPC buffered before repair"), Receipts->Begin(2, 1, [&]() { ++Executed; Receipts->Complete(2, true); }) == EAdmission::Buffered);
	Clients.ServerBroadcastClients[Player]->CurrentPacketId = 123;

	auto Client = MakeUnique<FTsRepRunnable>();
	auto Server = MakeUnique<FTsRepRunnable>();
	auto Tier = MakeUnique<FTsRepRunnable>();
	for (auto* R : {Client.Get(), Server.Get(), Tier.Get()}) R->CachedThreadId = FPlatformTLS::GetCurrentThreadId();
	Tier->DoEnableTrigger(ERepFun_ObjPlayer_Tier1, true);
	Server->ObjResyncThreadTypesForTests = {ERepFun_ObjPlayer_Tier1};
	Client->ClientPrimarySessionToken = Primary;
	Client->ClientSocketPrimarySessionToken = Primary;
	Client->ServerEndpointPrimarySessionToken = Primary;
	Client->ClientPlayerId.Store(Player);
	Client->ServerPort.Store(7777);
	Client->ActiveWireSessionId.Store(Wire);
	Client->RemoteServerAddress = Endpoint.ToInternetAddr(ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM));
	FString SocketError;
	Client->ClientSocket = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536, &SocketError);
	if (!TestNotNull(TEXT("isolated socket created"), Client->ClientSocket)) return false;
	int32 Sent = 0, Fanouts = 0, Acks = 0;
	TArray<uint8> RequestBytes, AckBytes;
	Client->ObjResyncSendForTests = [&](const FTsRepWriter& Writer)
	{
		++Sent; RequestBytes.Reset(); RequestBytes.Append(static_cast<const uint8*>(Writer.GetData()), int32(Writer.GetDataSize())); return int32(Writer.GetDataSize());
	};
	Server->ObjResyncDispatchForTests = [&](ETsRepFunType Type, const FTsRepWriter& Writer)
	{
		++Fanouts;
		TestEqual(TEXT("handler targets object tier"), Type, ERepFun_ObjPlayer_Tier1);
		FTsRepReader Reader(Writer.GetData(), Writer.GetDataSize(), false);
		uint64 P = 0, G = 0, T = 0, W = 0; uint32 Id = 0; uint8 Mask = 0;
		Reader << P; Reader << G; Reader << T; Reader << W; Reader << Id; Reader << Mask;
		TestEqual(TEXT("queued command retains player"), P, Player);
		TestEqual(TEXT("queued command retains endpoint generation"), G, Generation);
		TestEqual(TEXT("queued command retains primary token"), T, Primary);
		TestEqual(TEXT("queued command retains wire"), W, Wire);
		Tier->PushCommonPendingData(C_ResendObjsToOwner, Writer.GetData(), Writer.GetDataSize());
	};
	Tier->ObjResyncSendForTests = [&](const FTsRepWriter& Writer)
	{
		++Acks; AckBytes.Reset(); AckBytes.Append(static_cast<const uint8*>(Writer.GetData()), int32(Writer.GetDataSize())); return int32(Writer.GetDataSize());
	};
	Client->PacketIDManager.RecordSkippedRange(10, 12, false, 100.0);
	Client->PacketIDManager.PrepareSkippedRequest(false, 13, 130.0);
	Client->PacketIDManager.RecordSkippedRange(20, 21, true, 130.0);
	Client->ClientTickObjResync(130.0);
	Client->ClientTickObjResync(130.0);
	TestEqual(TEXT("abandonment sends exactly one actual datagram"), Sent, 1);
	if (!TestEqual(TEXT("request is prefix + uint32 + CRC trailer"), RequestBytes.Num(), 29)) return false;
	TsRepWireCompat::FValidatedClientDatagram Validated;
	TestTrue(TEXT("new request passes public preflight"), TsRepWireCompat::ValidateClientDatagram(RequestBytes.GetData(), RequestBytes.Num(), true, Validated));
	TestEqual(TEXT("new enum value is appended"), uint8(Msg_ObjResyncRequest), uint8(35));
	TestEqual(TEXT("legacy sentinel unchanged"), uint8(Msg_Max), uint8(34));
	TestEqual(TEXT("internal command numbering unchanged"), uint8(C_RemoveTsRepArchive), uint8(35));
	TestTrue(TEXT("request uses normal CRC flag"), Validated.bHasCRC);
	uint16 CRC = 0; FMemory::Memcpy(&CRC, RequestBytes.GetData() + 27, sizeof(CRC));
	TestEqual(TEXT("FinalizeC2SDatagram stamped exact body"), CRC, FTsRepUtils::ComputeDatagramCRC16(RequestBytes.GetData(), 27));
	FTsRepWriter Unknown;
	TsRepClientWire::WriteMessagePrefix(Unknown, {7777, 7777, Player, Wire, 0}, static_cast<EClientSendMessageType>(127));
	Unknown << uint32(1);
	TestFalse(TEXT("unknown peer extension dropped safely"), TsRepWireCompat::ValidateClientDatagram(Unknown.GetData(), Unknown.GetDataSize(), true, Validated));
	TestFalse(TEXT("truncated request rejected"), TsRepWireCompat::ValidateClientDatagram(RequestBytes.GetData(), RequestBytes.Num() - 1, true, Validated));
	TArray<uint8> Oversized = RequestBytes; Oversized.Add(0);
	TestFalse(TEXT("request suffix rejected"), TsRepWireCompat::ValidateClientDatagram(Oversized.GetData(), Oversized.Num(), true, Validated));

	// Exercise the authenticated production reader, after its upstream CRC trailer removal.
	auto Receive = [&](const FTsRepEndpointKey& Source, uint64 InWire)
	{
		FTsRepReader Reader(RequestBytes.GetData() + 9, RequestBytes.Num() - 9 - 2, false);
		Server->ReadMessageFromClient(Reader, Source, InWire, true, 0);
	};
	Receive(Endpoint, Wire - 1);
	FTsRepEndpointKey WrongEndpoint;
	FTsRepEndpointKey::Parse(TEXT("192.0.2.200"), 54321, WrongEndpoint);
	Receive(WrongEndpoint, Wire);
	TestEqual(TEXT("stale wire and foreign endpoint never fan out"), Fanouts, 0);
	Receive(Endpoint, Wire);
	TestEqual(TEXT("authenticated request invokes resend command once"), Fanouts, 1);
	Receive(Endpoint, Wire);
	TestEqual(TEXT("server coalesces duplicate"), Fanouts, 1);
	Tier->ServerTickCommonPendingData();
	TestEqual(TEXT("existing resend handler emits handoff ACK"), Acks, 1);
	TestEqual(TEXT("resync does not reset server packet namespace"), Clients.ServerBroadcastClients[Player]->CurrentPacketId, uint16(123));
	TestEqual(TEXT("resync cannot execute buffered C2S successor"), Executed, 0);
	TestTrue(TEXT("resync retains route receiver"), Receipts == Clients.ServerBroadcastClients[Player]->ReliableRPCReceipts);
	TestEqual(TEXT("buffered RPC payload retained"), Receipts->GetBufferedBytes(), int64(1));
	Client->ClientRawRPCReceipts.QueueOnce(Wire, 50);
	if (!TestEqual(TEXT("ACK wire shape"), AckBytes.Num(), 17)) return false;
	AckBytes.Last() ^= 1;
	TestFalse(TEXT("corrupt ACK cannot clear recovery"), Client->ClientReceiveObjResyncAck(AckBytes.GetData(), AckBytes.Num()));
	AckBytes.Last() ^= 1;
	TestTrue(TEXT("correlated production ACK completes repair handoff"), Client->ClientReceiveObjResyncAck(AckBytes.GetData(), AckBytes.Num()));
	TestFalse(TEXT("completed request no longer pending"), Client->PacketIDManager.bObjResyncNeeded);
	TestEqual(TEXT("completed handoff clears tracked raw/divided obligations"), Client->PacketIDManager.SkippedRanges.Num(), 0);
	TestFalse(TEXT("completion preserves S2C RPC duplicate history"), Client->ClientRawRPCReceipts.QueueOnce(Wire, 50));
	TestTrue(TEXT("missing C2S predecessor still executable"), Receipts->Begin(1) == EAdmission::Execute);
	Receipts->Complete(1, true);
	TestEqual(TEXT("buffered successor drains in strict order"), Executed, 1);

	Server->ObjResyncServerLimits.Empty();
	TestTrue(TEXT("server first rate-limit slot"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary, Wire, 2, 200.0));
	TestFalse(TEXT("server inclusive window rejects early repeat"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary, Wire, 2, 204.99));
	TestTrue(TEXT("server next window permits bounded retry"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary, Wire, 2, 205.0));
	TestFalse(TEXT("stale generation rejected"), Server->ServerHandleObjResyncRequest(Player, Generation - 1, Primary, Wire, 2, 210.0));
	TestFalse(TEXT("stale primary rejected"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary - 1, Wire, 2, 210.0));
	ServerEnabled->Set(0, ECVF_SetByCode);
	TestFalse(TEXT("server cvar off ignores extension"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary, Wire, 2, 210.0));
	ServerEnabled->Set(1, ECVF_SetByCode);
	Server->PendingStreamRestarts.Add(Player, {Generation, Primary});
	TestFalse(TEXT("travel stream restart supersedes resync"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary, Wire, 2, 210.0));
	Server->PendingStreamRestarts.Empty();
	ClientEnabled->Set(0, ECVF_SetByCode);
	Client->PacketIDManager.bObjResyncNeeded = true;
	Client->ClientTickObjResync(220.0);
	TestEqual(TEXT("disabled client actually sends nothing"), Sent, 1);
	// Exercise real client send gating and server fallback, with deterministic clocks.
	ClientEnabled->Set(1, ECVF_SetByCode);
	Client->PacketIDManager = FPacketIDManager{};
	const int32 SentBeforeBudget = Sent;
	double BudgetNow = FPlatformTime::Seconds() + 100;
	for (int32 i = 0; i < 10; ++i)
	{
		Client->PacketIDManager.bObjResyncNeeded = true;
		Client->ClientTickObjResync(BudgetNow);
		TestTrue(TEXT("budget incident completed"), Client->PacketIDManager.ObserveObjResyncAck(Wire,
			Client->PacketIDManager.ObjResyncRequestId, 1, 1, BudgetNow));
		BudgetNow += 100;
	}
	Client->PacketIDManager.bObjResyncNeeded = true;
	for (int32 i = 0; i < 10; ++i) Client->ClientTickObjResync(BudgetNow + i);
	TestEqual(TEXT("eleventh client datagram never sent"), Sent - SentBeforeBudget, 10);
	TestEqual(TEXT("production client exhaustion logged once"), Client->PacketIDManager.NumClientObjResyncBudgetExhausted, uint64(1));
	IConsoleVariable* KickPolicy = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.KickOnLargeRawPacketGap"));
	const int32 OldKickPolicy = KickPolicy->GetInt();
	ON_SCOPE_EXIT { KickPolicy->Set(OldKickPolicy, ECVF_SetByCode); };
	// Avoid adding test resync commands to the tier while checking the Main policy.
	Server->ObjResyncDispatchForTests = [&](ETsRepFunType, const FTsRepWriter&) { ++Fanouts; };
	for (int32 Policy : {0, 1})
	{
		KickPolicy->Set(Policy, ECVF_SetByCode);
		Server->ObjResyncServerLimits.Empty();
		const uint64 BeforeExhausted = Server->NumServerObjResyncBudgetExhausted;
		const int32 BeforeFanouts = Fanouts;
		double Now = 1000;
		const double Delays[] = {5, 10, 20, 40, 60, 60, 60, 60, 60};
		TestTrue(TEXT("server first budget admission"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary, Wire, 77, Now));
		for (double Delay : Delays)
		{
			TestFalse(TEXT("server exponential backoff holds repeated ID"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary, Wire, 77, Now + Delay - 0.001));
			Now += Delay;
			TestTrue(TEXT("server exact backoff boundary admits retry"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary, Wire, 77, Now));
		}
		for (uint32 NewId = 78; NewId < 88; ++NewId)
			TestFalse(TEXT("changing IDs cannot evade exhausted server budget"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary, Wire, NewId, Now + 1000));
		TestEqual(TEXT("server caps actual fanouts including repeated IDs"), Fanouts - BeforeFanouts, 10);
		TestEqual(TEXT("server logs/counts exhaustion once"), Server->NumServerObjResyncBudgetExhausted - BeforeExhausted, uint64(1));
		TestEqual(TEXT("existing proven restart invoked only with kick policy enabled"), Server->PendingStreamRestarts.Contains(Player), Policy != 0);
		TestEqual(TEXT("restart request does not rewind packet IDs"), Clients.ServerBroadcastClients[Player]->CurrentPacketId, uint16(123));
		Server->PendingStreamRestarts.Empty();
		TestFalse(TEXT("same wire remains exhausted after restart request clears"), Server->ServerHandleObjResyncRequest(Player, Generation, Primary, Wire, 99, Now + 2000));
	}
	// Queued old-route commands must also revalidate at execution, not merely admission.
	TestTrue(TEXT("same-wire refresh published"), Cache.TryPublishEndpointRoute(Player, Primary, Generation + 1, Wire));
	TestFalse(TEXT("same-wire route refresh retains exhausted budget"), Server->ServerHandleObjResyncRequest(Player, Generation + 1, Primary, Wire, 100, 10000.0));
	Cache.TryPublishEndpointRoute(Player, Primary, Generation + 2, Wire + 1);
	Tier->ServerTickCommonPendingData();
	TestEqual(TEXT("stale queued resends cannot ACK successor route"), Acks, 1);
	TestTrue(TEXT("authenticated new wire resets server budget/backoff"), Server->ServerHandleObjResyncRequest(Player, Generation + 2, Primary, Wire + 1, 100, 1.0));
	TestEqual(TEXT("new server wire has only one fanout"), Server->ObjResyncServerLimits[Player].Fanouts, 1);
	return true;
}

#endif
