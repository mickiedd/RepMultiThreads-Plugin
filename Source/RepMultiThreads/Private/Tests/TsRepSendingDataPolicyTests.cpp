// Regression coverage for the ServerTickSendingData ownership-transfer and in-place sort policy.
// Run with: Automation RunTests RepMultiThreads.SendingDataPolicy

#include "Misc/AutomationTest.h"
#include "TsRepSendingDataPolicy.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "TsRepProtocal.h"
#include "TsRepRouterQueuePolicy.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepSendingDataPolicy_PromotionOwnership,
	"RepMultiThreads.SendingDataPolicy.PromotionOwnership",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepSendingDataPolicy_PromotionOwnership::RunTest(const FString&)
{
	const uint8 Payload[] = { 0x10, 0x20, 0x30, 0x40 };

	FServerSideData* LegacySource = new FServerSideData{
		1001,
		EServerRawDataType::DataType_ObjSpecify_Reliable,
		Payload,
		UE_ARRAY_COUNT(Payload),
		7,
		3,
		true,
		42,
		1234,
		5678};
	FServerSideData* const LegacyOriginal = LegacySource;
	void* const LegacyOriginalPayload = LegacySource->Data;
	FServerSideData* LegacyReady = TsRepSendingDataPolicy::PromoteToReadyBatch(
		LegacySource, /*bTransferOwnership=*/false);

	TestTrue(TEXT("Legacy promotion leaves the original owned by the caller"), LegacySource == LegacyOriginal);
	TestTrue(TEXT("Legacy promotion allocates a different data object"), LegacyReady != LegacyOriginal);
	TestTrue(TEXT("Legacy promotion deep-copies the payload allocation"), LegacyReady->Data != LegacyOriginalPayload);
	TestTrue(TEXT("Legacy promotion preserves payload bytes"),
		FMemory::Memcmp(LegacyReady->Data, Payload, UE_ARRAY_COUNT(Payload)) == 0);
	TestEqual(TEXT("Legacy promotion preserves player"), LegacyReady->ToPlayerId, static_cast<PLAYER_UNIQUE_TYPE>(1001));
	TestTrue(TEXT("Legacy promotion preserves raw type"),
		LegacyReady->RawDataType == EServerRawDataType::DataType_ObjSpecify_Reliable);
	TestEqual(TEXT("Legacy promotion preserves priority"), LegacyReady->Priority, 7);
	TestEqual(TEXT("Legacy promotion preserves retry count"), LegacyReady->RetryCount, 3);
	TestTrue(TEXT("Legacy promotion preserves resend state"), LegacyReady->bIsResend);
	TestEqual(TEXT("Legacy promotion preserves packet id"), LegacyReady->OriginalPacketID, static_cast<uint16>(42));
	TestEqual(TEXT("Legacy promotion preserves endpoint generation"), LegacyReady->EndpointGeneration, static_cast<uint64>(1234));
	TestEqual(TEXT("Legacy promotion preserves primary session token"), LegacyReady->PrimarySessionToken, static_cast<uint64>(5678));
	delete LegacySource;
	LegacySource = nullptr;
	delete LegacyReady;

	FServerSideData* TransferSource = new FServerSideData{
		2002,
		EServerRawDataType::DataType_RPC_Client_Reliable,
		Payload,
		UE_ARRAY_COUNT(Payload),
		5,
		2,
		true,
		77,
		2468,
		1357};
	FServerSideData* const TransferOriginal = TransferSource;
	void* const TransferOriginalPayload = TransferSource->Data;
	const double OriginalAddedTime = TransferSource->AddedTimeSeconds;
	const double OriginalSortTime = TransferSource->TimeSeconds;
	FServerSideData* TransferReady = TsRepSendingDataPolicy::PromoteToReadyBatch(
		TransferSource, /*bTransferOwnership=*/true);

	TestNull(TEXT("Transfer promotion clears the source owner"), TransferSource);
	TestTrue(TEXT("Transfer promotion preserves the data-object allocation"), TransferReady == TransferOriginal);
	TestTrue(TEXT("Transfer promotion preserves the payload allocation"), TransferReady->Data == TransferOriginalPayload);
	TestTrue(TEXT("Transfer promotion preserves payload bytes"),
		FMemory::Memcmp(TransferReady->Data, Payload, UE_ARRAY_COUNT(Payload)) == 0);
	TestTrue(TEXT("Transfer promotion refreshes the equal-priority sort timestamp"),
		TransferReady->TimeSeconds >= OriginalSortTime);
	TestEqual(TEXT("Transfer promotion preserves queue-age metadata"),
		TransferReady->AddedTimeSeconds, OriginalAddedTime);
	TestEqual(TEXT("Transfer promotion preserves player"), TransferReady->ToPlayerId, static_cast<PLAYER_UNIQUE_TYPE>(2002));
	TestTrue(TEXT("Transfer promotion preserves raw type"),
		TransferReady->RawDataType == EServerRawDataType::DataType_RPC_Client_Reliable);
	TestEqual(TEXT("Transfer promotion preserves priority"), TransferReady->Priority, 5);
	TestEqual(TEXT("Transfer promotion preserves retry count"), TransferReady->RetryCount, 2);
	TestTrue(TEXT("Transfer promotion preserves resend state"), TransferReady->bIsResend);
	TestEqual(TEXT("Transfer promotion preserves packet id"), TransferReady->OriginalPacketID, static_cast<uint16>(77));
	TestEqual(TEXT("Transfer promotion preserves endpoint generation"), TransferReady->EndpointGeneration, static_cast<uint64>(2468));
	TestEqual(TEXT("Transfer promotion preserves primary session token"), TransferReady->PrimarySessionToken, static_cast<uint64>(1357));
	delete TransferSource; // Intentionally safe after the ownership hand-off (nullptr).
	delete TransferReady;

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepSendingDataPolicy_BatchSelectionAndOrdering,
	"RepMultiThreads.SendingDataPolicy.BatchSelectionAndOrdering",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepSendingDataPolicy_BatchSelectionAndOrdering::RunTest(const FString&)
{
	const uint8 Payload = 0xAB;
	auto MakeItem = [&Payload](const int32 Priority, const double TimeSeconds)
	{
		FServerSideData* Item = new FServerSideData{
			3003,
			EServerRawDataType::DataType_ObjSpecify,
			&Payload,
			sizeof(Payload),
			Priority};
		Item->TimeSeconds = TimeSeconds;
		return Item;
	};

	FServerSideData* PriorityTwo = MakeItem(2, 1.0);
	FServerSideData* PriorityOneLate = MakeItem(1, 20.0);
	FServerSideData* PriorityOneEarly = MakeItem(1, 10.0);
	FServerSideData* EqualKey = MakeItem(1, 10.0);

	TestFalse(TEXT("Equal sort keys are not strictly before one another"),
		TsRepSendingDataPolicy::ShouldSendBefore(*PriorityOneEarly, *EqualKey));
	TestFalse(TEXT("Equal-key ordering is false in both directions"),
		TsRepSendingDataPolicy::ShouldSendBefore(*EqualKey, *PriorityOneEarly));

	TArray<FServerSideData*> MapOwnedBatch = {
		PriorityTwo,
		PriorityOneLate,
		PriorityOneEarly};
	TArray<FServerSideData*> LegacyScratch;
	TArray<FServerSideData*>& LegacySelected = TsRepSendingDataPolicy::SelectBatchForSort(
		MapOwnedBatch, LegacyScratch, /*bTransferOwnership=*/false);
	TestTrue(TEXT("Legacy mode selects the scratch pointer-array copy"), &LegacySelected == &LegacyScratch);
	TsRepSendingDataPolicy::SortReadyBatch(LegacySelected);
	TestTrue(TEXT("Legacy sort keeps the map-owned first pointer unchanged"), MapOwnedBatch[0] == PriorityTwo);
	TestTrue(TEXT("Legacy sort orders lower priority first"), LegacySelected[0] == PriorityOneEarly);
	TestTrue(TEXT("Legacy sort uses timestamp within a priority"), LegacySelected[1] == PriorityOneLate);
	TestTrue(TEXT("Legacy sort places higher numeric priority last"), LegacySelected[2] == PriorityTwo);

	LegacyScratch.Empty(); // It never owns the pointed-to allocations.
	TArray<FServerSideData*>& TransferSelected = TsRepSendingDataPolicy::SelectBatchForSort(
		MapOwnedBatch, LegacyScratch, /*bTransferOwnership=*/true);
	TestTrue(TEXT("Transfer mode selects the map-owned array"), &TransferSelected == &MapOwnedBatch);
	TsRepSendingDataPolicy::SortReadyBatch(TransferSelected);
	TestTrue(TEXT("Transfer mode sorts the map array in place"), MapOwnedBatch[0] == PriorityOneEarly);
	TestTrue(TEXT("In-place sort preserves the timestamp tie-break"), MapOwnedBatch[1] == PriorityOneLate);
	TestTrue(TEXT("In-place sort preserves the priority ordering"), MapOwnedBatch[2] == PriorityTwo);

	for (FServerSideData* Item : MapOwnedBatch)
	{
		delete Item;
	}
	delete EqualKey;
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepSendingDataPolicy_LivePacketSizingBoundary,
	"RepMultiThreads.SendingDataPolicy.LivePacketSizingBoundary",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepSendingDataPolicy_LivePacketSizingBoundary::RunTest(const FString&)
{
	constexpr SIZE_T MaxDatagramBytes = 1024;
	constexpr SIZE_T LargestFullPayload =
		MaxDatagramBytes - TsRepSendingDataPolicy::MaxLivePacketHeaderBytes;

	TestEqual(TEXT("The maximum live full-packet payload reserves the 11-byte header"),
		static_cast<uint64>(LargestFullPayload), static_cast<uint64>(1013));
	TestTrue(TEXT("A 1013-byte live payload fits in one datagram"),
		TsRepSendingDataPolicy::FitsSingleDatagram(
			LargestFullPayload, MaxDatagramBytes, /*bReplay=*/false));
	TestFalse(TEXT("A 1014-byte live payload must use the divided path"),
		TsRepSendingDataPolicy::FitsSingleDatagram(
			LargestFullPayload + 1, MaxDatagramBytes, /*bReplay=*/false));
	TestFalse(TEXT("A 1023-byte live payload remains on the divided path"),
		TsRepSendingDataPolicy::FitsSingleDatagram(
			MaxDatagramBytes - 1, MaxDatagramBytes, /*bReplay=*/false));
	TestTrue(TEXT("Replay payloads remain exempt from live datagram division"),
		TsRepSendingDataPolicy::FitsSingleDatagram(
			MaxDatagramBytes * 2, MaxDatagramBytes, /*bReplay=*/true));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepSendingDataPolicy_MergedPacketWireBudget,
	"RepMultiThreads.SendingDataPolicy.MergedPacketWireBudget",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepSendingDataPolicy_MergedPacketWireBudget::RunTest(const FString&)
{
	using namespace TsRepSendingDataPolicy;
	constexpr SIZE_T BufferBytes = 1024;
	constexpr EServerRawDataType Reliable = EServerRawDataType::DataType_RPC_ObjNetMulticast_Reliable;
	constexpr EServerRawDataType Unreliable = EServerRawDataType::DataType_ObjSpecify;
	FMergeBudget Budget;
	FTsRepWriter_BunchData Writer;
	Writer.SerializePacketHeader(uint64(123), uint16(1), true);
	const uint8 Payload[48] = {};
	for (uint16 Id = 1; Id <= 19; ++Id)
	{
		TestTrue(TEXT("The reliable prefix fits"), Budget.CanAppend(sizeof(Payload), true, BufferBytes));
		Budget.Add(sizeof(Payload), true);
		Writer.SerializeBunchHeader(Reliable, uint16(sizeof(Payload)), Id);
		Writer.CopyFrom(Payload, sizeof(Payload));
	}
	TestEqual(TEXT("The budget includes all reliable headers"), uint64(Budget.WireBytes), uint64(1007));
	TestFalse(TEXT("One more reliable byte would hit the router's exclusive 1024-byte limit"),
		Budget.CanAppend(1, true, BufferBytes));
	TestTrue(TEXT("Two unreliable bytes fit because the header has no packet ID"),
		Budget.CanAppend(2, false, BufferBytes));
	Budget.Add(2, false);
	Writer.SerializeBunchHeader(Unreliable, uint16(2));
	Writer.CopyFrom(Payload, 2);
	TestEqual(TEXT("Predicted bytes match the mixed packet on the wire"),
		uint64(Budget.WireBytes + MaxLivePacketHeaderBytes), uint64(Writer.GetDataSize()));
	TestTrue(TEXT("The router admits the 1023-byte result"),
		TsRepRouterQueuePolicy::EvaluateClientQueueAdmission(0, 0, Writer.GetDataSize(), 0, 0, BufferBytes)
			== TsRepRouterQueuePolicy::EClientQueueAdmission::Accepted);

	FMergeBudget SmallBunches;
	for (int32 Index = 0; Index < 92; ++Index) SmallBunches.Add(6, true);
	TestFalse(TEXT("Header-heavy batches split even below the legacy payload cap"),
		SmallBunches.CanAppend(6, true, BufferBytes));
	FMergeBudget PayloadCap;
	PayloadCap.Add(900, false);
	TestFalse(TEXT("The existing payload cap still applies"), PayloadCap.CanAppend(22, false, BufferBytes));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepSendingDataPolicy_DividedReliableIdentity,
	"RepMultiThreads.SendingDataPolicy.DividedReliableIdentity",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepSendingDataPolicy_DividedReliableIdentity::RunTest(const FString&)
{
	using namespace TsRepSendingDataPolicy;
	constexpr uint16 DataBytes = 1008;
	constexpr EServerRawDataType Type = EServerRawDataType::DataType_ObjSpecify_Reliable;
	FMergeBudget Budget;
	Budget.Add(DataBytes, true);
	TestFalse(TEXT("The complete bunch requires divided delivery even though the data alone fits"),
		FitsRoutedDatagram(Budget.WireBytes, 1024, false));
	TestTrue(TEXT("Replay remains exempt"), FitsRoutedDatagram(Budget.WireBytes, 1024, true));
	for (const uint16 OriginalId : {uint16(0), uint16(42)})
	{
		FTsRepWriter_BunchData Writer;
		if (OriginalId) Writer.SerializeBunchHeader(Type, DataBytes, OriginalId);
		else Writer.SerializeBunchHeader(Type, DataBytes);
		FTsRepReader_BunchData Reader(Writer.GetBuffer(), Writer.GetDataSize());
		EServerRawDataType ReadType = EServerRawDataType::DataType_None;
		uint16 ReadBytes = 0, ReadId = 0;
		Reader.ExtractBunchHeader(ReadType, ReadBytes, ReadId);
		TestTrue(TEXT("Divided bunch header remains valid"), !Reader.HasReadError() && ReadType == Type);
		TestEqual(TEXT("A new divided bunch uses zero and a resend retains its ID"), ReadId, OriginalId);
		TestEqual(TEXT("Divided payload length is preserved"), ReadBytes, DataBytes);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FTsRepSendingDataPolicy_ReplayAdmissionOwnership,
    "RepMultiThreads.SendingDataPolicy.ReplayAdmissionOwnership",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepSendingDataPolicy_ReplayAdmissionOwnership::RunTest(const FString&)
{
    const uint8 Payload[] = { 0x10, 0x20 };
    for (const bool Transfer : {false, true})
    {
        auto Recording = std::make_shared<TsRepClientFlowControl::FReplayRecordingState>();
        FServerSideData* Pending = new FServerSideData{
            0, EServerRawDataType::DataType_RPC_Client_Reliable,
            Payload, sizeof(Payload), 5};
        Pending->ReplayRecord = TsRepClientFlowControl::FReplayRecord::TryCreate(Recording);
        FServerSideData* Ready = TsRepSendingDataPolicy::PromoteToReadyBatch(Pending, Transfer);
        delete Pending;
        TestTrue(TEXT("Promotion keeps the replay admission alive"), Recording->IsRecording());
        TestTrue(TEXT("Ready record retains its recording identity"),
            Ready->ReplayRecord && Ready->ReplayRecord->State == Recording);
        if (Ready->ReplayRecord) Ready->ReplayRecord->Complete(true);
        delete Ready;
        TestTrue(TEXT("A delivered record releases its admission exactly once"), Recording->Finalize());
    }
    return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
