// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Regression coverage for NS_Object delivery when a referenced actor's NetGUID has not reached
// the client GuidCache yet. This exercises the real FTsRepArchive wire writer/reader four times with the
// same reliable payload: unresolved for three deliveries, then resolved on the fourth replay.
//
// Console shortcut: Automation RunTests RepMultiThreads.ObjectReference

#include "Misc/AutomationTest.h"
#include "UObject/Package.h"
#include "Engine/Texture2D.h"
#include "TsRepArchive.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepObjectReference_UnresolvedReliableReplay,
	"RepMultiThreads.ObjectReference.UnresolvedReliableReplay",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepObjectReference_UnresolvedReliableReplay::RunTest(const FString&)
{
	const FString Key = TEXT("SubActor1");
	constexpr uint64 TargetObjectId = 0x12345678ull;

	FTsRepArchive Sender;
	Sender.AddNetType(Key, NS_Object, Reliable_All);
	TestTrue(TEXT("Sender accepts the object reference"), Sender.PushObject(Key, TargetObjectId));

	FBitWriter Writer(1024, true);
	FString WriteDebug;
	Sender.WriteFullData(Writer, true, WriteDebug);
	TestFalse(TEXT("Wire payload was produced"), Writer.IsError());
	TestTrue(TEXT("Wire payload is non-empty"), Writer.GetNumBytes() > 0);

	FTsRepArchive Receiver;
	Receiver.AddNetType(Key, NS_Object, Reliable_All);

	UObject* const ExpectedObject = NewObject<UTexture2D>(GetTransientPackage());
	UObject* const ReceiverObject = NewObject<UTexture2D>(GetTransientPackage());
	int32 ResolveCalls = 0;
	int32 ApplyCalls = 0;
	uint64 AppliedObjectId = 0;

	const FTsRepScalarApplyDelegate PreviousApplyDelegate = GTsRepScalarApplyDelegate;
	GTsRepScalarApplyDelegate.BindLambda(
		[&](UObject* InOwner, const FString& InKey, ETsNetSerializationParamType InType, const void* InValue, int32 InSize)
		{
			if (InOwner != ReceiverObject || InKey != Key || InType != NS_Object ||
				InSize != static_cast<int32>(sizeof(uint64)) || !InValue)
			{
				return false;
			}
			++ApplyCalls;
			AppliedObjectId = *static_cast<const uint64*>(InValue);
			return true;
		});

	GTsRepObjectReferenceResolverTestDelegate.BindLambda(
		[&](uint64 InObjectId, UObject*) -> UObject*
		{
			++ResolveCalls;
			if (InObjectId != TargetObjectId)
			{
				return nullptr;
			}
			return ResolveCalls >= 4 ? ExpectedObject : nullptr;
		});

	// SerializeDataToObject reports an error whenever a packet applies no property. That is the
	// intentional result of each unresolved delivery, so consume exactly those expected logs.
	AddExpectedError(TEXT("SerializeFromReader applied no property"),
		EAutomationExpectedErrorFlags::Contains, 3);
	for (int32 Attempt = 1; Attempt <= 3; ++Attempt)
	{
		FString ReadDebugInfo;
		ETsRepApplyOutcome ApplyOutcome = ETsRepApplyOutcome::Applied;
		const bool bApplied = Receiver.SerializeDataToObject(
			Writer.GetData(), Writer.GetNumBytes(), ReceiverObject,
			ReadDebugInfo, false, &ApplyOutcome);

		TestFalse(*FString::Printf(TEXT("Unresolved delivery %d is not reported as applied"), Attempt), bApplied);
		TestEqual(*FString::Printf(TEXT("Unresolved delivery %d reports NothingApplied"), Attempt),
			ApplyOutcome, ETsRepApplyOutcome::NothingApplied);
		TestEqual(*FString::Printf(TEXT("Resolver called once for delivery %d"), Attempt), ResolveCalls, Attempt);
		TestEqual(*FString::Printf(TEXT("Delivery %d does not invoke the property setter"), Attempt), ApplyCalls, 0);
		TestTrue(*FString::Printf(TEXT("Delivery %d keeps the unresolved reference pending"), Attempt),
			Receiver.HasPendingObjectReferenceForTest(Key));
		TestEqual(*FString::Printf(TEXT("Pending reference records attempt %d"), Attempt),
			Receiver.GetPendingObjectReferenceAttemptsForTest(Key), Attempt);
		TestFalse(*FString::Printf(TEXT("Delivery %d does not cache the unresolved raw GUID"), Attempt),
			Receiver.HasCachedObjectReferenceForTest(Key));
		TestFalse(*FString::Printf(TEXT("Delivery %d does not mark the unresolved reference applied"), Attempt),
			Receiver.HasAppliedObjectReferenceForTest(Key));
	}

	// Replay the exact same reliable bytes a fourth time. Before the fix, an unresolved delivery
	// cached ObjectId and a later replay was discarded as identical. It must now resolve, apply
	// exactly once, and clear the pending state.
	FString ReplayDebugInfo;
	ETsRepApplyOutcome ReplayOutcome = ETsRepApplyOutcome::DecodeFailed;
	const bool bReplayApplied = Receiver.SerializeDataToObject(
		Writer.GetData(), Writer.GetNumBytes(), ReceiverObject,
		ReplayDebugInfo, false, &ReplayOutcome);

	TestTrue(TEXT("Resolved reliable replay is applied"), bReplayApplied);
	TestEqual(TEXT("Resolved reliable replay reports Applied"),
		ReplayOutcome, ETsRepApplyOutcome::Applied);
	TestEqual(TEXT("Resolver called again for the fourth delivery"), ResolveCalls, 4);
	TestEqual(TEXT("Property setter invoked exactly once"), ApplyCalls, 1);
	TestEqual(TEXT("Applied setter receives the original target GUID"),
		AppliedObjectId, TargetObjectId);
	TestFalse(TEXT("Resolved replay clears pending state"),
		Receiver.HasPendingObjectReferenceForTest(Key));
	TestTrue(TEXT("Resolved GUID enters the identical-value cache only after application"),
		Receiver.HasCachedObjectReferenceForTest(Key));
	TestTrue(TEXT("Resolved reference is marked applied/ack-eligible"),
		Receiver.HasAppliedObjectReferenceForTest(Key));

	GTsRepObjectReferenceResolverTestDelegate.Unbind();
	GTsRepScalarApplyDelegate = PreviousApplyDelegate;
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
