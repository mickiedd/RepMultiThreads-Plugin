// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"
#include "TsRepArchive.h"
#include "TsRepClientFlowControl.h"

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepWriteBatchTest,
	"RepMultiThreads.PreparedWrite.BatchRespectsRecipientMask",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepWriteBatchTest::RunTest(const FString&)
{
	FTsRepArchive Archive;
	Archive.AddNetType(TEXT("Score"), NS_BigInt, Reliable_None);
	Archive.AddNetType(TEXT("Private"), NS_BigInt, Reliable_None, false, COND_AutonomousOnly);
	Archive.AddNetType(TEXT("Others"), NS_BigInt, Reliable_None, false, COND_SkipOwner);
	Archive.PushBigInt(TEXT("Score"), 100);
	Archive.PushBigInt(TEXT("Private"), 222);
	Archive.PushBigInt(TEXT("Others"), 333);

	FTsRepWriteBatch Batch;
	TSREP_DEBUG_STR_LOCAL(Debug);
	uint64 Player = 1000;
	for (bool bOwner : {false, false, true, true, false})
	{
		FBitWriter Expected(256, true);
		Archive.SetReplicationEvaluationStateForTest(++Player, true, true, true, false);
		const auto ExpectedStatus = Archive.Write(Player, Expected, bOwner TSREP_DEBUG_STR_TAIL(Debug));
		Archive.SetReplicationEvaluationStateForTest(++Player, true, true, true, false);
		const auto Token = Archive.PrepareWriteForRecipient(Player, bOwner);
		if (!TestTrue(TEXT("Ready after visibility filtering"), Token.IsReady())) return false;
		Batch.RewindScratch();
		const auto ActualStatus = Archive.WritePrepared(Player, Batch.Scratch, bOwner, Token,
			nullptr TSREP_DEBUG_STR_TAIL(Debug), &Batch);
		TestEqual(TEXT("Same delivery status"), ActualStatus, ExpectedStatus);
		TestEqual(TEXT("Exact bit count"), Batch.Scratch.GetNumBits(), Expected.GetNumBits());
		TestTrue(TEXT("Only visible fields are serialized"),
			Expected.GetNumBytes() > 0 && Expected.GetNumBytes() == Batch.Scratch.GetNumBytes() &&
			FMemory::Memcmp(Expected.GetData(), Batch.Scratch.GetData(), Expected.GetNumBytes()) == 0);
		TestFalse(TEXT("Each recipient commits its own mask"), Archive.HasAnyChanged(Player));
	}
	TestEqual(TEXT("One encoding retained per archive"), Batch.Encoded.Num(), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepDeferredStringTest,
	"RepMultiThreads.Archive.PendingStringOwnership",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepDeferredStringTest::RunTest(const FString&)
{
	FTsRepArchive Archive;
	{
		FString Source = TEXT("old");
		Archive.PushStr(TEXT("Caption"), Source);
		Source = TEXT("latest");
		Archive.PushStr(TEXT("Caption"), Source);
		Source[0] = TEXT('X');
	}
	Archive.AddNetType(TEXT("Caption"), NS_String, Reliable_None);
	TestEqual(TEXT("Last value owns its text across deferred registration"),
		Archive.GetPropertyValueByName(TEXT("Caption")), FString(TEXT("latest")));

	FTsRepPropertyInfo Value;
	Value.Init(TEXT("Caption"), NS_String, false, Reliable_None, COND_None);
	*Value.GetValuePtr<FString>() = TEXT("original");
	FTsRepPropertyInfo Copy(Value);
	FTsRepPropertyInfo Assigned;
	Assigned = Value;
	Value.Clear();
	TestEqual(TEXT("Copy has independent storage"), *Copy.GetValuePtr<FString>(), FString(TEXT("original")));
	TestEqual(TEXT("Assignment has independent storage"), *Assigned.GetValuePtr<FString>(), FString(TEXT("original")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepRawStructDeltaTest,
	"RepMultiThreads.Archive.UnalignedStructDelta",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRawStructDeltaTest::RunTest(const FString&)
{
	FTsRepArchive Archive;
	Archive.AddNetType(TEXT("Blob"), NS_Struct, Reliable_None);
	uint8 Data[] = { 1, 2, 3 };
	TestTrue(TEXT("First three-byte value"), Archive.PushRawStruct(TEXT("Blob"), Data, 3));
	TestFalse(TEXT("Allocation padding does not cause a second delta"), Archive.PushRawStruct(TEXT("Blob"), Data, 3));
	TestTrue(TEXT("Different length is a change"), Archive.PushRawStruct(TEXT("Blob"), Data, 2));
	Data[1] = 9;
	TestTrue(TEXT("Different bytes are a change"), Archive.PushRawStruct(TEXT("Blob"), Data, 2));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepNativeResetTest,
	"RepMultiThreads.Archive.NativeZeroReset",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepNativeResetTest::RunTest(const FString&)
{
	for (const auto Type : { NS_UStruct, NS_FRepMovement })
	{
		FTsRepArchive Archive;
		Archive.AddNetType(TEXT("State"), Type, Reliable_All);
		TArray<uint8> Data = { 1, 2, 3 };
		Archive.PushStruct(TEXT("State"), Data);
		Data.Init(0, 3);
		Archive.PushStruct(TEXT("State"), Data);
		TestFalse(TEXT("All-zero native payload was stored"),
			Archive.PushRawStruct(TEXT("State"), Data.GetData(), Data.Num()));
	}
	FTsRepArchive Typed;
	Typed.AddNetType(TEXT("Flag"), NS_Bool, Reliable_None);
	Typed.PushBool(TEXT("Flag"), true);
	const FString Initial = Typed.GetPropertyValueByName(TEXT("Flag"));
	Typed.PushNumber(TEXT("Flag"), 42);
	TestEqual(TEXT("A mismatched update cannot overwrite a bool"), Typed.GetPropertyValueByName(TEXT("Flag")), Initial);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepWriterStorageTest,
	"RepMultiThreads.Archive.WriterStorage",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepWriterStorageTest::RunTest(const FString&)
{
	FTsRepWriter Writer;
	FString Empty;
	TArray<uint8> Encoded;
	FMemoryWriter Reference(Encoded);
	Reference << Empty;
	Writer << Empty;
	TestEqual(TEXT("Empty string size with prefix"), Writer.GetDataSize(), SIZE_T(Encoded.Num() + 2));
	TestTrue(TEXT("Wire bytes match UE serialization"),
		FMemory::Memcmp(Writer.GetData(2), Encoded.GetData(), Encoded.Num()) == 0);

	Writer.Reset();
	const FString Value(TEXT("native parameter retained across growth"));
	Writer.PlaceNative(Value);
	Writer.Reserve(64);
	Writer.Reserve(512);
	Writer.Reserve(4096);
	TestEqual(TEXT("Placed string survives spills and reallocations"),
		*static_cast<const FString*>(Writer.GetData()), Value);
	Writer.Reset();
	TestTrue(TEXT("Placed parameter destroyed once"), Writer.PlacedObjects.IsEmpty());

	TMap<int32, FTsRepWriter> Map;
	for (int32 Index = 0; Index < 128; ++Index) Map.FindOrAdd(Index) << Index;
	for (int32 Index = 0; Index < 128; ++Index)
	{
		TestTrue(TEXT("Inline data survives map growth"), Map.FindChecked(Index).IsEqual(&Index, sizeof(Index)));
	}
	return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepBatchQueueTest,
	"RepMultiThreads.SendingDataPolicy.QueueBatchBounds",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepBatchQueueTest::RunTest(const FString&)
{
	using namespace TsRepClientFlowControl;
	TBoundedFairQueue<int> Queue;
	FQueueLimits Limits;
	Limits.PeerItems = 4;
	auto Push = [&](uint64 Peer, int Value)
	{
		return Queue.TryPush(Peer, 4, 1.0, Limits, [Value] { return new int(Value); });
	};
	for (int i = 0; i < 4; ++i)
	{
		TestTrue(TEXT("Peer one admitted"), Push(1, 2 * i));
		TestTrue(TEXT("Peer two admitted"), Push(2, 2 * i + 1));
	}
	TestFalse(TEXT("Per-peer cap retained"), Push(2, 99));
	decltype(Queue)::FDelivery Items[3];
	TestEqual(TEXT("Empty budget"), Queue.PopBatch(Items, 3, 0), SIZE_T(0));
	int Expected = 0;
	for (int Round = 0; Round < 30; ++Round)
	{
		const auto Count = Queue.PopBatch(Items, 3, 5);
		if (!TestEqual(TEXT("Byte budget plus at most one"), Count, SIZE_T(2))) return false;
		for (int i = 0; i < 2; ++i)
		{
			TestEqual(TEXT("Round robin across compaction"), *Items[i].Data, Expected++);
			TestTrue(TEXT("Original timestamp retained"), IsExpired(Items[i].Added, 6.0, 5.0));
			delete Items[i].Data;
			TestTrue(TEXT("Consumed slot readmitted"), Push(i + 1, 8 + Round * 2 + i));
		}
	}
	const auto Count = Queue.PopBatch(Items, 3, 65535);
	TestEqual(TEXT("Item cap"), Count, SIZE_T(3));
	for (SIZE_T i = 0; i < Count; ++i) delete Items[i].Data;
	Queue.Close();
	TestTrue(TEXT("Closed queue empty and rejects new work"), Queue.Num() == 0 && !Push(1, 0));
	return true;
}
#endif
