// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepReliableRpcReceiver.h"
#include "TsRepReliableRpcTracker.h"
#include "TsRepClientWire.h"
#include "TsRepWireCompat.h"
#include "TsRepThread.h"
#include "TsRep.h"
#include "RepUtils.h"
#include "Structs/ServerSideStructs.h"
#include "Async/Async.h"
#include "Async/ParallelFor.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS
extern int32 GRPCAckedTryCountMax;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepReliableRPCRetryBacklogTest,
	"RepMultiThreads.IPv6.ClientWire.ReliableRetryBacklogPacing",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReliableRPCRetryBacklogTest::RunTest(const FString& Parameters)
{
	FTsRepReliableRpcTracker Sender;
	const TArray<uint8> Packet{1, 2, 3, 4};
	const double StalledAt = FPlatformTime::Seconds() - 18.0;
	for (uint32 Id = 1; Id <= 4; ++Id)
	{
		if (!TestEqual(TEXT("backlog allocates the expected receipt"), Sender.AllocateId(), Id)) return false;
		Sender.Track(Id, Packet);
		Sender.PendingAcks[Id].TimeStamp = StalledAt + static_cast<double>(Id) * 0.001;
	}

	struct FDrainResult
	{
		TArray<uint32> RetriedIds;
		bool bExactBytes = true;
		bool bImmediateExtraRetry = false;
		bool bTerminal = false;
	};
	const FDrainResult Result = Async(EAsyncExecution::Thread, [&]()
	{
		FDrainResult OnWorker;
		for (int32 Attempt = 0; Attempt < 4; ++Attempt)
		{
			uint32 Id = 0;
			TArray<uint8> Bytes;
			if (!Sender.DrainOldestTimedOut(3.0f, Id, Bytes)) break;
			OnWorker.RetriedIds.Add(Id);
			OnWorker.bExactBytes &= Bytes == Packet;
		}
		uint32 ExtraId = 0;
		TArray<uint8> ExtraBytes;
		OnWorker.bImmediateExtraRetry = Sender.DrainOldestTimedOut(3.0f, ExtraId, ExtraBytes);
		OnWorker.bTerminal = Sender.HasTerminalFailure();
		return OnWorker;
	}).Get();
	TestEqual(TEXT("a long stall makes each overdue receipt eligible once"), Result.RetriedIds.Num(), 4);
	for (int32 Index = 0; Index < Result.RetriedIds.Num(); ++Index)
	{
		TestEqual(TEXT("retry pass drains receipts in oldest-first order"), Result.RetriedIds[Index], uint32(Index + 1));
	}
	TestTrue(TEXT("each retry replays the original serialized bytes"), Result.bExactBytes);
	TestFalse(TEXT("immediate receive ticks cannot consume a second attempt"), Result.bImmediateExtraRetry);
	TestFalse(TEXT("a backlog does not exhaust retry budget in one pass"), Result.bTerminal);
	for (uint32 Id = 1; Id <= 4; ++Id)
	{
		TestEqual(TEXT("one retry charged to each receipt"), Sender.PendingAcks[Id].TryCount, 1);
	}
	TestEqual(TEXT("no outstanding receipt is discarded after the stall"), Sender.NumPending(), 4);

	// The receive cap can leave the final ACK in the kernel queue after the last
	// retry deadline. Grace begins at that deadline, not when unrelated traffic
	// first arrives, and cannot be refreshed indefinitely by later datagrams.
	const int32 SavedRetryLimit = GRPCAckedTryCountMax;
	GRPCAckedTryCountMax = 1;
	Sender.Reset();
	auto DrainWithBacklog = [&]()
	{
		uint32 Id = 0;
		TArray<uint8> Bytes;
		return Async(EAsyncExecution::Thread, [&]()
		{
			return Sender.DrainOldestTimedOut(3.0f, Id, Bytes, true);
		}).Get();
	};

	// Multiple receipts at the retry ceiling must share one stable grace deadline.
	// The old per-entry loop reset the deadline for every receipt, so a receive
	// backlog could keep the session alive indefinitely.
	Sender.Reset();
	const double TerminalSentAt = FPlatformTime::Seconds() - 4.0;
	for (uint32 Id = 1; Id <= 2; ++Id)
	{
		Sender.AllocateId();
		Sender.Track(Id, Packet);
		Sender.PendingAcks[Id].TryCount = 1;
		Sender.PendingAcks[Id].TimeStamp = TerminalSentAt;
	}
	TestFalse(TEXT("multiple terminal receipts start one bounded grace"), DrainWithBacklog());
	TestFalse(TEXT("multiple terminal receipts initially remain deferred"), Sender.HasTerminalFailure());
	TestEqual(TEXT("equal deadlines select a stable lowest receipt ID"), Sender.ReceiveBacklogGraceRPCID, uint32(1));
	const double GraceStartedAt = Sender.ReceiveBacklogGraceStartSeconds;
	const uint32 RetryDuringGrace = Sender.AllocateId();
	Sender.Track(RetryDuringGrace, Packet);
	Sender.PendingAcks[RetryDuringGrace].TimeStamp = TerminalSentAt;
	TestTrue(TEXT("ordinary RPC still retries while terminal receipts await queued ACKs"), DrainWithBacklog());
	TestEqual(TEXT("ordinary retry does not restart terminal grace"), Sender.ReceiveBacklogGraceStartSeconds, GraceStartedAt);
	Sender.ReceiveBacklogGraceStartSeconds =
		FPlatformTime::Seconds() - FTsRepReliableRpcTracker::ReceiveBacklogGraceSeconds - 0.1;
	TestFalse(TEXT("multiple terminal receipts fail after the shared grace"), DrainWithBacklog());
	TestTrue(TEXT("multiple terminal receipts cannot defer terminal failure"), Sender.HasTerminalFailure());
	TestEqual(TEXT("terminal failure retains every outstanding obligation"), Sender.NumPending(), 3);

	// A drained receive queue removes the reason for any extra grace.
	Sender.Reset();
	const uint32 NoBacklogId = Sender.AllocateId();
	Sender.Track(NoBacklogId, Packet);
	Sender.PendingAcks[NoBacklogId].TryCount = 1;
	Sender.PendingAcks[NoBacklogId].TimeStamp = TerminalSentAt;
	TestFalse(TEXT("terminal receipt initially gets receive grace"), DrainWithBacklog());
	TestFalse(TEXT("empty receive queue does not produce an extra retry"), Async(EAsyncExecution::Thread, [&]()
	{
		uint32 Id = 0;
		TArray<uint8> Bytes;
		return Sender.DrainOldestTimedOut(3.0f, Id, Bytes, false);
	}).Get());
	TestTrue(TEXT("empty receive queue ends terminal grace immediately"), Sender.HasTerminalFailure());

	Sender.Reset();
	const uint32 WaitingForQueuedAck = Sender.AllocateId();
	Sender.Track(WaitingForQueuedAck, Packet);
	Sender.PendingAcks[WaitingForQueuedAck].TryCount = 1;
	Sender.PendingAcks[WaitingForQueuedAck].TimeStamp = FPlatformTime::Seconds() - 4.0;
	TestFalse(TEXT("queued ACK does not trigger another send at retry ceiling"), DrainWithBacklog());
	TestFalse(TEXT("receive backlog defers a newly due terminal decision"), Sender.HasTerminalFailure());
	TestTrue(TEXT("grace starts at terminal deadline"), Sender.ReceiveBacklogGraceStartSeconds > 0.0);
	Sender.Acknowledge(WaitingForQueuedAck);
	TestFalse(TEXT("ACK during receive grace needs no retry"), DrainWithBacklog());
	TestFalse(TEXT("ACK during receive grace keeps the session healthy"), Sender.HasTerminalFailure());
	TestEqual(TEXT("ACK clears the receive-backlog grace"), Sender.ReceiveBacklogGraceStartSeconds, 0.0);

	const uint32 NeverAcked = Sender.AllocateId();
	Sender.Track(NeverAcked, Packet);
	Sender.PendingAcks[NeverAcked].TryCount = 1;
	Sender.PendingAcks[NeverAcked].TimeStamp = FPlatformTime::Seconds() - 4.0;
	TestFalse(TEXT("new missing ACK gets one bounded receive grace"), DrainWithBacklog());
	Sender.ReceiveBacklogGraceStartSeconds =
		FPlatformTime::Seconds() - FTsRepReliableRpcTracker::ReceiveBacklogGraceSeconds - 0.1;
	TestFalse(TEXT("sustained backlog never creates an extra retry"), DrainWithBacklog());
	TestTrue(TEXT("sustained backlog cannot defer terminal failure past two seconds"), Sender.HasTerminalFailure());
	TestEqual(TEXT("terminal failure retains the missing receipt"), Sender.NumPending(), 1);
	GRPCAckedTryCountMax = SavedRetryLimit;
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepReliableRPCStallPauseTest,
	"RepMultiThreads.IPv6.ClientWire.ReliableRetryStallPause",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReliableRPCStallPauseTest::RunTest(const FString& Parameters)
{
	FTsRepReliableRpcTracker Sender;
	const TArray<uint8> Packet{9, 8, 7, 6};
	const uint32 RPCID = Sender.AllocateId();
	Sender.Track(RPCID, Packet);
	Sender.PendingAcks[RPCID].TryCount = 1;
	Sender.PendingAcks[RPCID].TimeStamp = FPlatformTime::Seconds() - 60.0;

	const int32 SavedRetryLimit = GRPCAckedTryCountMax;
	GRPCAckedTryCountMax = 3;
	const double PauseAt = FPlatformTime::Seconds();
	Sender.RestartTimeoutWindows(PauseAt);

	uint32 RetriedID = 0;
	TArray<uint8> RetriedBytes;
	TestFalse(TEXT("a paused receipt does not retry immediately after a game-thread stall"),
		Async(EAsyncExecution::Thread, [&]()
		{
			return Sender.DrainOldestTimedOut(3.0f, RetriedID, RetriedBytes);
		}).Get());
	TestFalse(TEXT("pausing timeout accounting does not mark the session terminal"), Sender.HasTerminalFailure());
	TestEqual(TEXT("pausing timeout accounting preserves the retry count"), Sender.PendingAcks[RPCID].TryCount, 1);
	TestTrue(TEXT("pausing timeout accounting preserves the serialized receipt"), Sender.PendingAcks[RPCID].Buffer == Packet);

	Sender.PendingAcks[RPCID].TimeStamp = FPlatformTime::Seconds() - 4.0;
	TestTrue(TEXT("the receipt retries after its post-stall timeout window expires"),
		Async(EAsyncExecution::Thread, [&]()
		{
			return Sender.DrainOldestTimedOut(3.0f, RetriedID, RetriedBytes);
		}).Get());
	TestEqual(TEXT("post-stall retry preserves the receipt ID"), RetriedID, RPCID);
	TestTrue(TEXT("post-stall retry preserves exact bytes"), RetriedBytes == Packet);
	TestEqual(TEXT("post-stall retry increments the bounded retry count once"), Sender.PendingAcks[RPCID].TryCount, 2);

	Sender.Reset();
	const uint32 TerminalID = Sender.AllocateId();
	Sender.Track(TerminalID, Packet);
	Sender.PendingAcks[TerminalID].TryCount = GRPCAckedTryCountMax;
	Sender.PendingAcks[TerminalID].TimeStamp = FPlatformTime::Seconds() - 60.0;
	Sender.RestartTimeoutWindows(FPlatformTime::Seconds());
	TestFalse(TEXT("pausing a terminal-budget receipt defers terminal failure until its new window expires"),
		Async(EAsyncExecution::Thread, [&]()
		{
			return Sender.DrainOldestTimedOut(3.0f, RetriedID, RetriedBytes);
		}).Get());
	TestFalse(TEXT("a stalled game thread does not consume the terminal receipt budget"), Sender.HasTerminalFailure());
	Sender.PendingAcks[TerminalID].TimeStamp = FPlatformTime::Seconds() - 4.0;
	TestFalse(TEXT("the terminal-budget receipt does not produce a fictitious resend"),
		Async(EAsyncExecution::Thread, [&]()
		{
			return Sender.DrainOldestTimedOut(3.0f, RetriedID, RetriedBytes);
		}).Get());
	TestTrue(TEXT("terminal failure still occurs after the paused timeout window"), Sender.HasTerminalFailure());

	GRPCAckedTryCountMax = SavedRetryLimit;
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepServerReliableRPCWindowTest,
	"RepMultiThreads.IPv6.ServerRPC.ReceiptWindow",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepServerReliableRPCWindowTest::RunTest(const FString& Parameters)
{
	using EAdmission = FTsRepReliableRpcReceiver::EAdmission;
	FTsRepReliableRpcReceiver Receiver;
	TestTrue(TEXT("zero cannot reserve a receipt"), Receiver.Begin(0) == EAdmission::Rejected);
	TestTrue(TEXT("first receipt reserves execution"), Receiver.Begin(1) == EAdmission::Execute);
	TestTrue(TEXT("duplicate while GT execution pending neither executes nor ACKs"), Receiver.Begin(1) == EAdmission::Pending);
	Receiver.Complete(1, false);
	TestTrue(TEXT("failed target resolution remains retryable"), Receiver.Begin(1) == EAdmission::Execute);
	Receiver.Complete(1, true);
	TestTrue(TEXT("lost ACK retry is acknowledged without execution"), Receiver.Begin(1) == EAdmission::Executed);
	TestEqual(TEXT("successful first execution advances receipt floor"), Receiver.GetCompletedThrough(), uint32(1));

	// Hold ID 2 while the entire bounded successor window is buffered.
	TArray<uint32> Ready;
	bool bAllLaterBuffered = true;
	for (uint32 Id = 3; Id <= TsRepReliableRPCWindowSize + 1; ++Id)
	{
		bAllLaterBuffered &= Receiver.Begin(Id, 4, [&Ready, Id]() { Ready.Add(Id); }) == EAdmission::Buffered;
		Receiver.Complete(Id, true); // A buffered ID cannot forge completion.
	}
	TestTrue(TEXT("out-of-order window buffers later unique RPCs"), bAllLaterBuffered);
	TestEqual(TEXT("missing low ID keeps the floor fixed"), Receiver.GetCompletedThrough(), uint32(1));
	TestEqual(TEXT("no later callback is released before the hole"), Ready.Num(), 0);
	TestTrue(TEXT("one past window gets no successful ACK"), Receiver.Begin(TsRepReliableRPCWindowSize + 2) == EAdmission::Rejected);
	TestTrue(TEXT("delayed low ID can still execute"), Receiver.Begin(2) == EAdmission::Execute);
	Receiver.Complete(2, true);
	for (uint32 Id = 3; Id <= TsRepReliableRPCWindowSize + 1; ++Id)
	{
		if (!TestEqual(TEXT("one successor released at a time"), Ready.Last(), Id)) return false;
		Receiver.Complete(Id, true);
	}
	TestEqual(TEXT("gap recovery commits the ordered receipt run"), Receiver.GetCompletedThrough(), TsRepReliableRPCWindowSize + 1);
	TestEqual(TEXT("committed receipt prefix releases bounded storage"), Receiver.NumPendingWindow(), 0);
	TestEqual(TEXT("all buffered bytes released"), Receiver.GetBufferedBytes(), int64(0));
	TestTrue(TEXT("very old retry remains acknowledged, never reexecutes"), Receiver.Begin(1) == EAdmission::Executed);
	TestTrue(TEXT("backpressured ID becomes eligible after recovery"), Receiver.Begin(TsRepReliableRPCWindowSize + 2) == EAdmission::Execute);

	FTsRepReliableRpcReceiver Concurrent;
	TAtomic<int32> Executions{0};
	ParallelFor(64, [&](int32) { if (Concurrent.Begin(1) == EAdmission::Execute) ++Executions; });
	TestEqual(TEXT("racing retries reserve only one callback"), Executions.Load(), 1);
	Concurrent.Complete(1, true);
	TestTrue(TEXT("racing receipt settles to executed"), Concurrent.Begin(1) == EAdmission::Executed);

	FTsRepReliableRpcTracker Sender;
	const TArray<uint8> Packet{1, 2, 3, 4};
	const uint32 First = Sender.AllocateId();
	Sender.Track(First, Packet);
	for (uint32 Id = 2; Id <= Sender.WindowSize; ++Id)
	{
		const uint32 Allocated = Sender.AllocateId();
		if (Allocated != Id) { AddError(TEXT("sender ID allocation changed or wrapped")); return false; }
		Sender.Track(Allocated, Packet);
		Sender.Acknowledge(Allocated); // Later ACKs must not free the sequence span around ID 1.
	}
	TestEqual(TEXT("IDs cross legacy uint8 range without reuse"), Sender.CurrentId, Sender.WindowSize);
	TestEqual(TEXT("only the lost first ACK remains outstanding"), Sender.NumPending(), 1);
	TestEqual(TEXT("one-past-window allocation is backpressured"), Sender.AllocateId(), uint32(0));
	TestFalse(TEXT("bounded backpressure is not terminal failure"), Sender.HasTerminalFailure());
	Sender.PendingAcks[First].TimeStamp = FPlatformTime::Seconds() - 4.0;
	uint32 RetriedId = 0;
	TArray<uint8> RetriedBytes;
	const bool bRetried = Async(EAsyncExecution::Thread, [&]()
	{
		return Sender.DrainOldestTimedOut(3.0f, RetriedId, RetriedBytes);
	}).Get();
	TestTrue(TEXT("three-second lost ACK retransmits original receipt"), bRetried);
	TestEqual(TEXT("retry preserves receipt ID"), RetriedId, First);
	TestTrue(TEXT("retry preserves byte-exact payload"), RetriedBytes == Packet);
	Sender.Acknowledge(First);
	Sender.Track(First, Packet);
	TestEqual(TEXT("late Track cannot resurrect an ACKed ID"), Sender.NumPending(), 0);
	TestEqual(TEXT("ACK recovery advances sender admission"), Sender.AllocateId(), Sender.WindowSize + 1);
	Sender.Track(Sender.CurrentId, Packet);
	Sender.PendingAcks[Sender.CurrentId].TryCount = MAX_int32;
	TestFalse(TEXT("last retry still gets its full ACK timeout"), Async(EAsyncExecution::Thread, [&]()
	{
		return Sender.DrainOldestTimedOut(3.0f, RetriedId, RetriedBytes);
	}).Get());
	TestFalse(TEXT("last retry cannot fail before its ACK window expires"), Sender.HasTerminalFailure());
	Sender.Acknowledge(Sender.CurrentId);
	TestFalse(TEXT("ACK of final retry prevents terminal close"), Async(EAsyncExecution::Thread, [&]()
	{
		return Sender.DrainOldestTimedOut(0.0f, RetriedId, RetriedBytes);
	}).Get());
	TestFalse(TEXT("late but in-window ACK leaves session healthy"), Sender.HasTerminalFailure());
	Sender.AllocateId();
	Sender.Track(Sender.CurrentId, Packet);
	Sender.PendingAcks[Sender.CurrentId].TryCount = MAX_int32;
	Sender.PendingAcks[Sender.CurrentId].TimeStamp = FPlatformTime::Seconds() - 4.0;
	TestFalse(TEXT("retry ceiling returns no fictitious success"), Async(EAsyncExecution::Thread, [&]()
	{
		return Sender.DrainOldestTimedOut(3.0f, RetriedId, RetriedBytes);
	}).Get());
	TestTrue(TEXT("retry exhaustion is terminal"), Sender.HasTerminalFailure());
	TestEqual(TEXT("terminal sender retains missing receipt obligation"), Sender.NumPending(), 1);
	TestEqual(TEXT("terminal sender refuses further IDs"), Sender.AllocateId(), uint32(0));

        // A secondary route can reject an object RPC while seamless travel is
        // replacing its target. Resuming must keep the same receipt namespace
        // and serialized bytes so the server can execute and ACK that RPC later.
        const uint32 TerminalReceipt = Sender.CurrentId;
        const TArray<uint8> TerminalPacket = Sender.PendingAcks[TerminalReceipt].Buffer;
        Sender.ResumeAfterTerminalFailure(FPlatformTime::Seconds());
        TestFalse(TEXT("resuming a temporary terminal failure clears the latch"), Sender.HasTerminalFailure());
        TestEqual(TEXT("resuming retains the unresolved receipt"), Sender.NumPending(), 1);
        TestEqual(TEXT("resuming resets only the retry window"), Sender.PendingAcks[TerminalReceipt].TryCount, 0);
        // 恢复后可以分配新 ID，但不能复用尚未确认的 ID。
        TestEqual(TEXT("resuming allocates a fresh nonconflicting receipt"), Sender.AllocateId(), TerminalReceipt + 1);
        TestTrue(TEXT("resuming keeps the original receipt pending"), Sender.PendingAcks.Contains(TerminalReceipt));
        Sender.PendingAcks[TerminalReceipt].TimeStamp = FPlatformTime::Seconds() - 4.0;
        TestTrue(TEXT("resumed receipt retransmits after its new timeout window"), Async(EAsyncExecution::Thread, [&]()
        {
                return Sender.DrainOldestTimedOut(3.0f, RetriedId, RetriedBytes);
        }).Get());
        TestEqual(TEXT("resumed retry keeps the original receipt ID"), RetriedId, TerminalReceipt);
        TestTrue(TEXT("resumed retry keeps the original serialized bytes"), RetriedBytes == TerminalPacket);

	Sender.Reset();
	Sender.CurrentId = MAX_uint32;
	TestEqual(TEXT("ID exhaustion cannot wrap into predecessor ID"), Sender.AllocateId(), uint32(0));
	TestTrue(TEXT("ID exhaustion requires a new wire session"), Sender.HasTerminalFailure());
	Sender.Reset();
	TestEqual(TEXT("new wire session starts a fresh nonzero namespace"), Sender.AllocateId(), uint32(1));

	FTsRepEndpointKey Endpoint;
	FTsRepEndpointKey::Parse(TEXT("192.0.2.9"), 49152, Endpoint);
	FServerSideClientInfo Client(1, 123);
	TestTrue(TEXT("install receipt-owning route"), Client.Reset(Endpoint, 1, 5));
	const auto Predecessor = Client.ReliableRPCReceipts;
	Predecessor->Begin(1);
	TestTrue(TEXT("exact retry preserves receipt ownership"), Client.Reset(Endpoint, 1, 5));
	TestTrue(TEXT("exact retry retains pending callback"), Client.ReliableRPCReceipts->Begin(1) == EAdmission::Pending);
	TestTrue(TEXT("successor route gets independent receipt state"), Client.Reset(Endpoint, 2, 5));
	Predecessor->Complete(1, true);
	TestTrue(TEXT("late predecessor completion cannot mark successor ID executed"), Client.ReliableRPCReceipts->Begin(1) == EAdmission::Execute);

	// Exercise the same producer queue used by the game-thread ACK callback. Its
	// captured lease, not a newly looked-up route, must survive the thread hop.
	auto Main = MakeUnique<FTsRepRunnable>();
	FTsRepWriter Ack; Ack << uint16(17) << uint32(0xA1B2C3D4u);
	TestTrue(TEXT("game-thread ACK producer accepts captured route"), Main->EnqueueClientSend(123,
		EServerRawDataType::DataType_ObjServerRPCAcked, Ack.GetData(), Ack.GetDataSize(), HIGH_PRIORITY,
		NO_NEED_RETRY, false, 0, 1, 5, nullptr, 0));
	bool bExpired = false;
	TUniquePtr<FServerSideData> Queued(Main->PendingToSentDataList.Pop(FPlatformTime::Seconds(), 60.0, bExpired));
	if (!TestTrue(TEXT("captured ACK is present in producer queue"), Queued.IsValid())) return false;
	TestFalse(TEXT("fresh ACK queue item is not expired"), bExpired);
	TestEqual(TEXT("ACK retains original endpoint generation"), Queued->EndpointGeneration, uint64(1));
	TestEqual(TEXT("ACK retains original primary token"), Queued->PrimarySessionToken, uint64(5));
	auto Cache = MakeUnique<FTsRepCache>();
	Cache->RegisterPrimarySession(123, 5, FGuid(1, 2, 3, 4));
	Cache->TryPublishEndpointRoute(123, 5, 1, 77);
	Cache->TryPublishEndpointRoute(123, 5, 2, 78);
	TestFalse(TEXT("queued ACK cannot cross a same-primary rebind"), Cache->IsEndpointRouteActive(
		123, Queued->EndpointGeneration, Queued->PrimarySessionToken));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepServerReliableRPCLayoutTest,
	"RepMultiThreads.IPv6.ServerRPC.LayoutAndNegotiation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepServerReliableRPCLayoutTest::RunTest(const FString& Parameters)
{
	TestEqual(TEXT("mandatory v3 reliable ID has four bytes"), sizeof(REL_RPCID_TYPE), SIZE_T(4));
	TestFalse(TEXT("old one-byte v3 peer cannot negotiate new layout"), TsRepWireCompat::IsCompatibleProtocol(3,
		TsRepWireCompat::TsRepAdvertisedFeatureBits & ~TsRepWireCompat::TsRepFeature_ReliableRPCReceipt32));
	const TsRepClientWire::FHeader Header{7777, 49152, 123, 456, 17};
	FNetworkGUID Target; Target.ObjectId = 127;
	const TArray<uint8> Payload{127, 2, 0, 99};
	for (const EClientSendMessageType Type : {Msg_ServerRPC, Msg_ObjServerRPC})
	{
		FTsRepWriter Writer;
		TestTrue(TEXT("production writer accepts full-width ID"), TsRepClientWire::WriteRPC(Writer, Header,
			Type, Target, 2, ETsRPCReliability::ReliableToAll, 0xA1B2C3D4u, Payload));
		TsRepWireCompat::FValidatedClientDatagram Parsed;
		TestTrue(TEXT("production validator accepts new layout"), TsRepWireCompat::ValidateClientDatagram(
			Writer.GetBuffer(), Writer.GetDataSize(), false, Parsed));
		constexpr SIZE_T ReceiptOffset = sizeof(uint8) + sizeof(uint64) + sizeof(uint16) + sizeof(uint8) +
			sizeof(EClientSendMessageType) + sizeof(uint16) + sizeof(uint64) + sizeof(NETWORK_GUID_TYPE_OVERRIDE) +
			sizeof(uint16) + sizeof(ETsRPCReliability);
		FTsRepReader Reader(Writer.GetBuffer() + ReceiptOffset, sizeof(uint32), false);
		uint32 Receipt = 0; Reader << Receipt;
		TestEqual(TEXT("all reliable ID bytes survive serialization"), Receipt, uint32(0xA1B2C3D4u));
		TArray<uint8> ZeroId; ZeroId.Append(Writer.GetBuffer(), Writer.GetDataSize());
		FMemory::Memzero(ZeroId.GetData() + ReceiptOffset, sizeof(uint32));
		TestFalse(TEXT("zero ID cannot masquerade as reliable"), TsRepWireCompat::ValidateClientDatagram(
			ZeroId.GetData(), ZeroId.Num(), false, Parsed));
		TestFalse(TEXT("truncated reliable ID is rejected"), TsRepWireCompat::ValidateClientDatagram(
			Writer.GetBuffer(), ReceiptOffset + 3, false, Parsed));
	}
	for (const bool bCRC : {false, true})
	{
		for (const SIZE_T Limit : {SIZE_T(1024), SIZE_T(TsRepRouterProtocol::MaxPublicDatagram)})
		{
			FTsRepWriter Prefix;
			const TArray<uint8> Empty;
			TsRepClientWire::WriteRPC(Prefix, Header, Msg_ServerRPC, Target, 2,
				ETsRPCReliability::ReliableToAll, 0xA1B2C3D4u, Empty);
			TArray<uint8> MaxPayload;
			MaxPayload.SetNumZeroed(Limit - Prefix.GetDataSize() - (bCRC ? sizeof(uint16) : 0));
			FTsRepWriter MaxRPC;
			TsRepClientWire::WriteRPC(MaxRPC, Header, Msg_ServerRPC, Target, 2,
				ETsRPCReliability::ReliableToAll, 0xA1B2C3D4u, MaxPayload);
			TArray<uint8> Datagram;
			Datagram.Append(MaxRPC.GetBuffer(), MaxRPC.GetDataSize());
			if (bCRC)
			{
				Datagram[0] |= TSREP_ROUTERMSG_HASCRC_FLAG;
				const uint16 CRC = FTsRepUtils::ComputeDatagramCRC16(Datagram.GetData(), Datagram.Num());
				FTsRepWriter Trailer; Trailer << CRC;
				Datagram.Append(Trailer.GetBuffer(), Trailer.GetDataSize());
			}
			const SIZE_T LocalBudget = Limit == 1024 ? 1024 : 10240;
			TestEqual(TEXT("RPC maximum includes complete ID and optional CRC"), SIZE_T(Datagram.Num()), Limit);
			TestTrue(TEXT("production preflight accepts exact RPC budget"), TsRepClientWire::FitsPublicDatagram(Datagram.Num(), LocalBudget));
			TsRepWireCompat::FValidatedClientDatagram Parsed;
			TestTrue(TEXT("maximum serialized RPC passes receive validator"), TsRepWireCompat::ValidateClientDatagram(
				Datagram.GetData(), Datagram.Num(), true, Parsed));
			Datagram.Add(0);
			TestFalse(TEXT("production preflight rejects one byte over RPC budget before send"), TsRepClientWire::FitsPublicDatagram(Datagram.Num(), LocalBudget));
			if (Limit == TsRepRouterProtocol::MaxPublicDatagram)
				TestFalse(TEXT("public oversize RPC also fails receive boundary"), TsRepWireCompat::ValidateClientDatagram(
					Datagram.GetData(), Datagram.Num(), true, Parsed));
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepReliableRPCOrderedDeferredTest,
	"RepMultiThreads.Reliability.OrderedRPC.ReorderFailureDeferredAndCaps",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReliableRPCOrderedDeferredTest::RunTest(const FString&)
{
	using EAdmission = FTsRepReliableRpcReceiver::EAdmission;
	FTsRepReliableRpcReceiver Receiver;
	for (uint32 Id = 1; Id < 10; ++Id) { Receiver.Begin(Id); Receiver.Complete(Id, true); }
	TArray<uint32> Ready;
	TestTrue(TEXT("11 waits for missing 10"), Receiver.Begin(11, 16, [&]() { Ready.Add(11); }) == EAdmission::Buffered);
	TestTrue(TEXT("duplicate buffered ID does not consume budget"), Receiver.Begin(11, 16, [](){}) == EAdmission::Pending);
	TestEqual(TEXT("buffered duplicate keeps byte count"), Receiver.GetBufferedBytes(), int64(16));
	TestTrue(TEXT("10 can execute"), Receiver.Begin(10) == EAdmission::Execute);
	TestEqual(TEXT("deferred 10 blocks 11 until completion"), Ready.Num(), 0);
	Receiver.Complete(10, false); // The same failure used by the 8 s deferred-object expiry.
	TestEqual(TEXT("failure does not release 11"), Ready.Num(), 0);
	TestTrue(TEXT("failed 10 is retryable"), Receiver.Begin(10) == EAdmission::Execute);
	Receiver.Complete(10, true);
	TestEqual(TEXT("only successful retry releases 11"), Ready.Num(), 1);
	TestTrue(TEXT("released ID remains pending until game-thread execution"), Receiver.Begin(11) == EAdmission::Pending);
	Receiver.Complete(11, true);
	TestTrue(TEXT("executed duplicate is re-ACKable"), Receiver.Begin(11) == EAdmission::Executed);
	TestEqual(TEXT("ordered floor advanced"), Receiver.GetCompletedThrough(), uint32(11));

	FTsRepReliableRpcReceiver Capped;
	TestTrue(TEXT("exact byte cap is admitted"), Capped.Begin(2, TsRepReliableRPCBufferMaxBytes, [](){}) == EAdmission::Buffered);
	TestTrue(TEXT("one byte past cap is retryable rejection"), Capped.Begin(3, 1, [](){}) == EAdmission::Rejected);
	TestTrue(TEXT("gap ID is never blocked by successor byte cap"), Capped.Begin(1) == EAdmission::Execute);
	Capped.Complete(1, true);
	Capped.Complete(2, true);
	TestTrue(TEXT("rejected successor can retry after budget release"), Capped.Begin(3) == EAdmission::Execute);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepReliableRPCLifetimeTest,
	"RepMultiThreads.Reliability.RPCLifetimeAndReservation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReliableRPCLifetimeTest::RunTest(const FString&)
{
	extern float GRPCAckedMaxLifetimeSeconds;
	FTsRepReliableRpcTracker Sender;
	const TArray<uint8> Packet{1, 2, 3};
	const uint32 Id = Sender.AllocateId();
	Sender.Track(Id, Packet, 17);
	const double FirstSent = Sender.PendingAcks[Id].FirstSentSeconds;
	Sender.PendingAcks[Id].TotalTryCount = 12;
	Sender.PendingAcks[Id].TryCount = 3;
	Sender.bTerminalFailure = true;
	Sender.ResumeAfterTerminalFailure(FirstSent + 1.0);
	TestFalse(TEXT("soft retry failure may resume"), Sender.HasTerminalFailure());
	TestEqual(TEXT("resume preserves total tries"), Sender.PendingAcks[Id].TotalTryCount, 12);
	TestEqual(TEXT("resume preserves lifetime origin"), Sender.PendingAcks[Id].FirstSentSeconds, FirstSent);
	Sender.PauseTimeoutWindows(FirstSent + 2.0);
	Sender.PauseTimeoutWindows(FirstSent + 100.0); // Repeated stall observations must not move the pause origin.
	TestFalse(TEXT("120 seconds paused cannot expire active lifetime"), Sender.CheckLifetimeLimit(FirstSent + 122.0));
	Sender.RestartTimeoutWindows(FirstSent + 122.0);
	TestEqual(TEXT("pause shifts lifetime origin by exactly 120 seconds"), Sender.PendingAcks[Id].FirstSentSeconds, FirstSent + 120.0);
	TestFalse(TEXT("resume does not fail immediately"), Sender.CheckLifetimeLimit(FirstSent + 122.0));
	TestTrue(TEXT("61 active seconds still fail after a 120 second stall"),
		Sender.CheckLifetimeLimit(FirstSent + 120.0 + FMath::Max(1.0f, GRPCAckedMaxLifetimeSeconds) + 1.0));
	Sender.ResumeAfterTerminalFailure(FirstSent + 3.0);
	TestTrue(TEXT("hard lifetime cannot be resumed"), Sender.HasLifetimeFailure() && Sender.HasTerminalFailure());
	FRPCPendingInfo Info;
	TestTrue(TEXT("failure diagnostics retain oldest RPC"), Sender.GetOldestPendingInfo(Info, FirstSent + 181.0));
	TestEqual(TEXT("diagnostic names RPC ID"), Info.Id, Id);
	TestEqual(TEXT("diagnostic names MsgId"), Info.MsgId, uint16(17));
	TestEqual(TEXT("diagnostic includes total tries"), Info.TotalTryCount, 12);
	TestEqual(TEXT("diagnostic excludes paused time"), Info.AgeSeconds, 61.0);
	Sender.Release(Id);
	TestEqual(TEXT("Release cannot erase a tracked packet"), Sender.NumPending(), 1);
	Sender.Reset();
	const uint32 Reserved = Sender.AllocateId();
	Sender.Release(Reserved);
	TestEqual(TEXT("failed serialization leaves no unsendable placeholder"), Sender.NumPending(), 0);
	// Production scope-exit ends the wire session after Release, before any later allocation.
	Sender.Reset();
	TestEqual(TEXT("next wire session has no ID hole"), Sender.AllocateId(), uint32(1));
	return true;
}

// A copied capture models the large payload owned by the production dispatch closure.
struct FTsRepDispatchCopyProbe
{
	int32* Copies;
	explicit FTsRepDispatchCopyProbe(int32& InCopies) : Copies(&InCopies) {}
	FTsRepDispatchCopyProbe(const FTsRepDispatchCopyProbe& Other) : Copies(Other.Copies) { ++*Copies; }
	FTsRepDispatchCopyProbe(FTsRepDispatchCopyProbe&& Other) : Copies(Other.Copies) {}
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepReliableRPCInlineDrainTest,
	"RepMultiThreads.Reliability.OrderedRPC.MoveAdmissionAndInlineDrain",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReliableRPCInlineDrainTest::RunTest(const FString&)
{
	using EAdmission = FTsRepReliableRpcReceiver::EAdmission;
	FTsRepReliableRpcReceiver Receiver;
	int32 Copies = 0;
	TArray<uint32> Executed;
	int32 Depth = 0, MaxDepth = 0;
	auto MakeDispatch = [&](uint32 Id) -> TFunction<void()>
	{
		return [&, Id, Probe = FTsRepDispatchCopyProbe(Copies)]()
		{
			MaxDepth = FMath::Max(MaxDepth, ++Depth);
			Executed.Add(Id);
			Receiver.Complete(Id, true);
			--Depth;
		};
	};
	for (uint32 Id = 2; Id <= 100; ++Id)
	{
		auto Dispatch = MakeDispatch(Id);
		TestTrue(TEXT("successors buffered behind one hole"), Receiver.Begin(Id, 1024, MoveTemp(Dispatch)) == EAdmission::Buffered);
		TestFalse(TEXT("buffered payload ownership moved"), bool(Dispatch));
	}
	auto Hole = MakeDispatch(1);
	TestTrue(TEXT("hole admits immediate execution"), Receiver.Begin(1, 1024, MoveTemp(Hole)) == EAdmission::Execute);
	TestTrue(TEXT("Execute retains caller payload"), bool(Hole));
	Hole();
	TestEqual(TEXT("100 RPCs complete in one drain, no task pump"), Executed.Num(), 100);
	TestTrue(TEXT("completion drain is iterative, not recursive"), MaxDepth <= 2);
	TestEqual(TEXT("admission never copies captured payload"), Copies, 0);
	for (int32 Index = 0; Index < Executed.Num(); ++Index) TestEqual(TEXT("execution stays ordered"), Executed[Index], uint32(Index + 1));
	TestEqual(TEXT("drain releases all buffered bytes"), Receiver.GetBufferedBytes(), int64(0));

	// Large bursts yield at the cap and resume on the game thread with valid ownership.
	for (uint32 Id = 102; Id <= 400; ++Id) Receiver.Begin(Id, 1, MakeDispatch(Id));
	auto NextHole = MakeDispatch(101);
	Receiver.Begin(101, 1, MoveTemp(NextHole));
	NextHole();
	TestEqual(TEXT("large burst yields after bounded inline successors"), Executed.Num(), 101 + FTsRepReliableRpcReceiver::MaxDrainPerTask);
	FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
	TestEqual(TEXT("yielded burst eventually completes"), Receiver.GetCompletedThrough(), uint32(400));
	return true;
}

#endif
