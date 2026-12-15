// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "TsRepReliableRPCReceiveHistory.h"
#include "TsRepThread.h"
#include "TsRepProtocal.h"
#include "TsRepSocket.h"
#include "TsRepRPCArchive.h"
#include "TsRep.h"
#include "Tests/TsRepRPCArrayTestObject.h"
#include "RepUtils.h"
#include "UObject/StrongObjectPtr.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientRPCCacheLifetimeTest,
	"RepMultiThreads.IPv6.ClientWire.ReliableRPCCacheLifetime",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientRPCCacheLifetimeTest::RunTest(const FString& Parameters)
{
	auto Cache = MakeUnique<FTsRepCache>();
	const REL_RPCID_TYPE First = Cache->ReliableRPCs.AllocateId();
	Cache->ReliableRPCs.Track(First, TArray<uint8>{1, 2, 3});
	Cache->OnClientWorldReset();
	Cache->Clear();
	TestEqual(TEXT("world/cache reset preserves pending reliable obligations"), Cache->ReliableRPCs.NumPending(), 1);
	TestEqual(TEXT("world/cache reset cannot reuse a receipt ID on the same wire"), Cache->ReliableRPCs.AllocateId(), First + 1);
	Cache->ReliableRPCs.Acknowledge(First);
	TestEqual(TEXT("old call remains independently acknowledgeable after travel"), Cache->ReliableRPCs.NumPending(), 1);
	Cache->ReliableRPCs.Reset();
	TestEqual(TEXT("explicit wire teardown empties pending state"), Cache->ReliableRPCs.NumPending(), 0);
	TestEqual(TEXT("replacement wire restarts its own namespace"), Cache->ReliableRPCs.AllocateId(), REL_RPCID_TYPE(1));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientRPCReceiveHistoryTest,
	"RepMultiThreads.IPv6.ClientWire.RPCReceiptHistoryWrap",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepClientRPCReceiveHistoryTest::RunTest(const FString& Parameters)
{
	FTsRepReliableRPCReceiveHistory History;
	TestTrue(TEXT("first RPC queues"), History.QueueOnce(99, 10));
	TestTrue(TEXT("later RPC queues while a gap remains"), History.QueueOnce(99, 12));
	TestTrue(TEXT("unseen late RPC fills the gap"), History.QueueOnce(99, 11));
	TestFalse(TEXT("older retransmission cannot execute twice"), History.QueueOnce(99, 10));
	TestFalse(TEXT("retransmitted gap fill cannot execute twice"), History.QueueOnce(99, 11));
	// Property-only traffic shares the sequence space and must advance the wrap epoch.
	for (uint32 ID = 13; ID < MAX_uint16; ++ID) History.Observe(99, uint16(ID));
	TestTrue(TEXT("last ID before wrap queues"), History.QueueOnce(99, MAX_uint16));
	TestTrue(TEXT("first nonzero ID after wrap queues"), History.QueueOnce(99, 1));
	TestFalse(TEXT("late pre-wrap duplicate stays suppressed"), History.QueueOnce(99, MAX_uint16));
	TestTrue(TEXT("late unseen pre-wrap call is not dropped by watermark"), History.QueueOnce(99, MAX_uint16 - 1));
	TestFalse(TEXT("late pre-wrap call is remembered"), History.QueueOnce(99, MAX_uint16 - 1));
	for (uint32 ID = 2; ID <= 10; ++ID) History.Observe(99, uint16(ID));
	TestTrue(TEXT("same numeric ID is new after a full observed sequence cycle"), History.QueueOnce(99, 10));
	TestFalse(TEXT("new cycle duplicate is suppressed"), History.QueueOnce(99, 10));
	TestTrue(TEXT("a replacement wire may reuse the numeric ID"), History.QueueOnce(100, 10));
	TestFalse(TEXT("zero session is never a reliable identity"), History.QueueOnce(0, 10));
	TestFalse(TEXT("zero packet ID is reserved"), History.QueueOnce(100, 0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientRPCReceiveDedupTest,
	"RepMultiThreads.IPv6.ClientWire.RPCReceiveTransactionDedup",
	EAutomationTestFlags::ClientContext | EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FTsRepClientRPCReceiveDedupTest::RunTest(const FString& Parameters)
{
	extern float GRPCDuplicateDetectionWindowSeconds;
	const TGuardValue<float> DetectionWindow(GRPCDuplicateDetectionWindowSeconds, 1.0f);
	const FGuid CacheGuid = FGuid::NewGuid();
	const uint64 CacheKey = (uint64(CacheGuid.A) << 32) | CacheGuid.B;
	const TArray<uint8> IdenticalArguments{1, 2, 3};
	const EServerRawDataType ReliableType = EServerRawDataType::DataType_RPC_ObjNetMulticast_Reliable;
	TestTrue(TEXT("first transport-identified call executes"),
		FTsRepRPCArchive::ShouldDispatchRPC(ReliableType, true, CacheKey, IdenticalArguments, 1));
	TestTrue(TEXT("distinct transport-identified call with identical arguments executes within one second"),
		FTsRepRPCArchive::ShouldDispatchRPC(ReliableType, true, CacheKey, IdenticalArguments, 1));
	TStrongObjectPtr<UTsRepRPCArrayTestObject> NativeTarget(NewObject<UTsRepRPCArrayTestObject>());
	UFunction* NativeFunction = NativeTarget->FindFunction(
		GET_FUNCTION_NAME_CHECKED(UTsRepRPCArrayTestObject, ClientReceiveStringArrayOnly));
	bool bFoundNativeMsg = false;
	const uint16 NativeMsg = FTsRepUtils::GetRPCFunctionIndex(NativeTarget.Get(), NativeFunction, bFoundNativeMsg);
	if (!TestTrue(TEXT("native reliable test function resolves"), bFoundNativeMsg)) return false;
	TArray<uint8> EmptyStringArray{0, 0};
	for (int32 Call = 0; Call < 2; ++Call)
	{
		NativeTarget->bWasCalled = false;
		if (FTsRepRPCArchive::ShouldDispatchRPC(ReliableType, true, CacheKey, EmptyStringArray, NativeMsg))
			TestTrue(TEXT("native dispatch reports actual execution"), FTsRepRPCArchive::LocalObjectExec(
				NativeMsg, EmptyStringArray, NativeTarget.Get(), NativeTarget->GetClass()));
		TestTrue(TEXT("each identical reliable call reaches native implementation"), NativeTarget->bWasCalled);
	}
	TestTrue(TEXT("legacy reliable path initially executes"),
		FTsRepRPCArchive::ShouldDispatchRPC(ReliableType, false, CacheKey + 1, IdenticalArguments, 1));
	TestFalse(TEXT("legacy reliable path retains payload heuristic"),
		FTsRepRPCArchive::ShouldDispatchRPC(ReliableType, false, CacheKey + 1, IdenticalArguments, 1));
	TestTrue(TEXT("unreliable path initially executes"),
		FTsRepRPCArchive::ShouldDispatchRPC(EServerRawDataType::DataType_RPC_ObjNetMulticast, true, CacheKey + 2, IdenticalArguments, 1));
	TestFalse(TEXT("unreliable flag cannot bypass payload heuristic"),
		FTsRepRPCArchive::ShouldDispatchRPC(EServerRawDataType::DataType_RPC_ObjNetMulticast, true, CacheKey + 2, IdenticalArguments, 1));
	TArray<uint8> NoArguments;
	TestFalse(TEXT("no execution result for unresolved native target"),
		FTsRepRPCArchive::LocalObjectExec(0, NoArguments, nullptr, nullptr));
	bool bExecuted = true;
	FNetworkGUID UnresolvedGUID;
	FString DebugInfo;
	TestFalse(TEXT("empty RPC cannot parse"), FTsRepRPCArchive::SerializeToObject(nullptr, 0,
		ReliableType, UnresolvedGUID, DebugInfo, false, false, &bExecuted));
	TestFalse(TEXT("failed parse never reports successful execution"), bExecuted);
	{
		FNetworkGUID ZeroArgumentGUID;
		ZeroArgumentGUID.ObjectId = 127;
		const TArray<uint8> ZeroArgumentFrame = FTsRepRPCArchive::GenerateRPCDataBuffer(
			EServerRawDataType::DataType_RPC_ObjServer, ZeroArgumentGUID, 49, nullptr, 0);
		uint16 ParsedMsgId = 0;
		FNetworkGUID ParsedGUID;
		TArray<uint8> ParsedPayload;
		TestTrue(TEXT("zero-argument object RPC header parses"),
			FTsRepRPCArchive::SerializeFromRawData(
				ZeroArgumentFrame.GetData(), ZeroArgumentFrame.Num(),
				EServerRawDataType::DataType_RPC_ObjServer,
				ParsedMsgId, ParsedPayload, ParsedGUID));
		TestEqual(TEXT("zero-argument RPC keeps its function index"), ParsedMsgId, uint16(49));
		TestEqual(TEXT("zero-argument RPC keeps its object GUID"), ParsedGUID.ObjectId, ZeroArgumentGUID.ObjectId);
		TestEqual(TEXT("zero-argument RPC has an empty payload"), ParsedPayload.Num(), 0);
	}
	{
		// Parsing the header is necessary but not sufficient: the failure that cost a day
		// (ServerInitState / RPCID 3) was that the empty payload made the frame unparseable, so
		// SerializeToObject bailed *before dispatch* and the server never sent an ACK. Assert the
		// property that actually gates that ACK — a real zero-argument function executes from a
		// header-only frame and reports success.
		UTsRepRPCArrayTestObject* ZeroArgTarget = NativeTarget.Get();
		UFunction* ZeroArgFunction = ZeroArgTarget->FindFunction(
			GET_FUNCTION_NAME_CHECKED(UTsRepRPCArrayTestObject, ClientReceiveNoArguments));
		bool bFoundZeroArgMsg = false;
		const uint16 ZeroArgMsg = FTsRepUtils::GetRPCFunctionIndex(
			ZeroArgTarget, ZeroArgFunction, bFoundZeroArgMsg);
		if (!TestTrue(TEXT("zero-argument test function resolves"), bFoundZeroArgMsg)) return false;
		FNetworkGUID ZeroArgGUID;
		ZeroArgGUID.ObjectId = 128;
		const TArray<uint8> ZeroArgFrame = FTsRepRPCArchive::GenerateRPCDataBuffer(
			EServerRawDataType::DataType_RPC_ObjClient_Reliable, ZeroArgGUID, ZeroArgMsg, nullptr, 0);
		uint16 FrameMsgId = 0;
		FNetworkGUID FrameGUID;
		TArray<uint8> FramePayload;
		TestTrue(TEXT("header-only frame parses for a real zero-argument function"),
			FTsRepRPCArchive::SerializeFromRawData(
				ZeroArgFrame.GetData(), ZeroArgFrame.Num(),
				EServerRawDataType::DataType_RPC_ObjClient_Reliable,
				FrameMsgId, FramePayload, FrameGUID));
		TestEqual(TEXT("parsed zero-argument frame carries no payload"), FramePayload.Num(), 0);
		TestEqual(TEXT("parsed zero-argument frame keeps the function index"), FrameMsgId, ZeroArgMsg);
		ZeroArgTarget->ResetCapture();
		TestTrue(TEXT("zero-argument RPC dispatches from an empty payload"),
			FTsRepRPCArchive::LocalObjectExec(
				FrameMsgId, FramePayload, ZeroArgTarget, ZeroArgTarget->GetClass()));
		TestEqual(TEXT("zero-argument RPC actually ran"), ZeroArgTarget->NoArgumentCallCount, 1);
		TestTrue(TEXT("zero-argument RPC reports the call"), ZeroArgTarget->bWasCalled);
	}
	TUniquePtr<FTsRepRunnable> Runnable = MakeUnique<FTsRepRunnable>();
	Runnable->ClientSocket = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536);
	if (!TestNotNull(TEXT("isolated receive socket"), Runnable->ClientSocket)) return false;
	ON_SCOPE_EXIT { Runnable->DestroyClientSocket(); };
	Runnable->ActiveWireSessionId.Store(99);
	int32 Receipts = 0, DividedAcks = 0;
	Runnable->ClientPacketCommitForTests = [&](uint16, uint16, uint16, EServerRawDataType) { ++Receipts; };
	Runnable->ClientDividedAckForTests = [&](uint16) { ++DividedAcks; };
	TArray<TSharedPtr<FClientSideObjData>> Objects;
	TArray<TSharedPtr<FClientSideRawData>> RPCs;
	auto Receive = [&](uint16 RawID, uint16 DividedID = 0, uint64 Wire = 99, bool bReliable = true, bool bReplay = false)
	{
		const EServerRawDataType Type = bReliable ? EServerRawDataType::DataType_RPC_ObjNetMulticast_Reliable
			: EServerRawDataType::DataType_RPC_ObjNetMulticast;
		FNetworkGUID GUID; GUID.ObjectId = 127;
		uint32 SameArgument = 42;
		const TArray<uint8> Payload = FTsRepRPCArchive::GenerateRPCDataBuffer(Type, GUID, 1, &SameArgument, sizeof(SameArgument));
		FTsRepWriter_BunchData Datagram;
		Datagram.SerializePacketHeader(Wire, 0, false);
		Datagram.SerializeBunchHeader(Type, static_cast<uint16>(Payload.Num()), RawID);
		Datagram.CopyFrom(Payload.GetData(), Payload.Num());
		return Runnable->ClientReceivePacketData(static_cast<int32>(Datagram.GetDataSize()), Datagram.GetBuffer(),
			Objects, RPCs, bReplay, false, DividedID);
	};
	for (const uint16 ID : {10, 12, 11, 10, 12, 11})
		TestTrue(TEXT("valid original/retransmitted datagrams remain acknowledged"), Receive(ID));
	TestEqual(TEXT("exactly three distinct identical-payload calls reach dispatch"), RPCs.Num(), 3);
	TestEqual(TEXT("duplicate packets still update transport receipt state"), Receipts, 6);
	for (const auto& RPC : RPCs)
		TestTrue(TEXT("live reliable calls bypass the equal-payload/time heuristic"), RPC->bReliableTransportDuplicateChecked);
	TestTrue(TEXT("fresh divided call may share numeric ID with raw stream"), Receive(0, 10));
	TestTrue(TEXT("duplicate divided envelope is accepted for ACK"), Receive(0, 10));
	TestEqual(TEXT("fresh divided RPC queues once independently from raw ID10"), RPCs.Num(), 4);
	TestEqual(TEXT("both divided copies ACK, preventing a resend loop"), DividedAcks, 2);
	TestTrue(TEXT("raw resend inside divided carrier retains raw identity"), Receive(10, 11));
	TestEqual(TEXT("new carrier cannot replay an already delivered raw RPC"), RPCs.Num(), 4);
	TestTrue(TEXT("unseen raw RPC inside divided carrier still queues"), Receive(13, 12));
	TestEqual(TEXT("mixed carrier does not suppress unseen raw RPC"), RPCs.Num(), 5);
	TestTrue(TEXT("unreliable call retains legacy dispatch behavior"), Receive(0, 0, 99, false));
	TestFalse(TEXT("unreliable call cannot bypass payload heuristic"), RPCs.Last()->bReliableTransportDuplicateChecked);
	TestTrue(TEXT("replay remains independently dispatchable"), Receive(10, 0, 99, true, true));
	TestFalse(TEXT("replay cannot bypass payload heuristic"), RPCs.Last()->bReliableTransportDuplicateChecked);
	const int32 BeforeReplacement = RPCs.Num();
	Runnable->ActiveWireSessionId.Store(100);
	TestFalse(TEXT("stale wire cannot reset the receipt history"), Receive(10));
	TestTrue(TEXT("successor wire owns fresh numeric IDs"), Receive(10, 0, 100));
	TestTrue(TEXT("successor retransmission is accepted for receipt only"), Receive(10, 0, 100));
	TestEqual(TEXT("only successor's first call reaches dispatch"), RPCs.Num(), BeforeReplacement + 1);
	auto ReceiveAck = [&](uint32 ID, int32 Bytes)
	{
		FTsRepWriter Body;
		Body << uint16(1);
		Body << ID;
		Body << uint8(0); // Available only for the oversized-frame rejection case.
		FTsRepWriter_BunchData Datagram;
		Datagram.SerializePacketHeader(uint64(100), 0, false);
		Datagram.SerializeBunchHeader(EServerRawDataType::DataType_ServerRPCAcked, uint16(Bytes), uint16(0));
		Datagram.CopyFrom(Body.GetBuffer(), Bytes);
		return Runnable->ClientReceivePacketData(static_cast<int32>(Datagram.GetDataSize()),
			Datagram.GetBuffer(), Objects, RPCs, false, false, 0);
	};
	TestFalse(TEXT("old uint8 ACK layout cannot acknowledge new reliable IDs"), ReceiveAck(1, 3));
	TestFalse(TEXT("truncated uint32 ACK is rejected"), ReceiveAck(1, 5));
	TestFalse(TEXT("zero reliable ACK is rejected"), ReceiveAck(0, 6));
	TestFalse(TEXT("trailing ACK bytes are rejected"), ReceiveAck(1, 7));
	TestTrue(TEXT("full uint32 ACK remains valid"), ReceiveAck(MAX_uint32, 6));
	return true;
}

#endif
