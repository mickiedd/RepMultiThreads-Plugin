// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Regression coverage for the "empty delta reported as a corrupt packet" loop.
//
// A change mask that selects zero properties is a well-formed payload carrying no data. It used to
// be indistinguishable from corruption: the receiver applied nothing, SerializeDataToObject returned
// false, and the client answered with Msg_NetGUIDNotAck - which made the server regenerate the same
// empty payload through RequestNewlyAdded. The loop only ended when the retry budget ran out, and
// the object stayed desynced for the rest of the session.
//
// Two independent guards are asserted here:
//   1. The sender does not produce the payload when every property is filtered out for a player.
//   2. The receiver consumes it as a successful no-op if it ever sees one anyway.
//
// Console shortcut: Automation RunTests RepMultiThreads.EmptyDelta

#include "Misc/AutomationTest.h"
#include "UObject/Package.h"
#include "Engine/Texture2D.h"
#include "TsRepArchive.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEmptyDelta_FilteredOutPropertiesProduceNoPayload,
	"RepMultiThreads.EmptyDelta.FilteredOutPropertiesProduceNoPayload",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepEmptyDelta_FilteredOutPropertiesProduceNoPayload::RunTest(const FString&)
{
	// COND_Never removes the only property, so the full-data write has nothing left to send.
	FTsRepArchive Sender;
	Sender.AddNetType(TEXT("NeverReplicated"), NS_Bool, Reliable_All, false, COND_Never);

	FBitWriter Writer(1024, true);
	FString WriteDebug;
	const bool bWroteAnything = Sender.WriteFullData(Writer, true, WriteDebug);

	TestFalse(TEXT("WriteFullData reports that nothing was written"), bWroteAnything);
	// The change mask alone costs bits and rounds up to a whole byte on the wire. Leaving those bits
	// behind is what put a one-byte 0x00 packet on the wire that the receiver could not tell apart
	// from a damaged payload, so the writer must come back completely empty - not merely small.
	TestEqual(TEXT("Writer is left completely empty, not holding a bare change mask"),
		static_cast<int32>(Writer.GetNumBits()), 0);
	TestEqual(TEXT("No bytes would be pushed"), static_cast<int32>(Writer.GetNumBytes()), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEmptyDelta_ReceivedEmptyDeltaIsANoOpNotAFailure,
	"RepMultiThreads.EmptyDelta.ReceivedEmptyDeltaIsANoOpNotAFailure",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepEmptyDelta_ReceivedEmptyDeltaIsANoOpNotAFailure::RunTest(const FString&)
{
	// One property, so the compact mask encoder picks the dense form: one mode bit (0 = dense) plus
	// one mask bit (0 = unchanged), flushed to the single byte 0x00. This is byte-for-byte the
	// payload observed in the field report.
	FTsRepArchive Receiver;
	Receiver.AddNetType(TEXT("SomeFlag"), NS_Bool, Reliable_All);

	UObject* const TargetObject = NewObject<UTexture2D>(GetTransientPackage());
	uint8 EmptyDelta = 0x00;

	FString DebugInfo;
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::Applied;
	const bool bConsumed = Receiver.SerializeDataToObject(&EmptyDelta, sizeof(EmptyDelta), TargetObject, DebugInfo, false, &Outcome);

	// No AddExpectedError here on purpose: an empty delta must not log an error at all. If the error
	// ever comes back, the automation framework fails this test on the unexpected log, which is
	// exactly the regression signal we want.
	TestTrue(TEXT("An empty delta is consumed successfully rather than rejected"), bConsumed);
	TestEqual(TEXT("Outcome distinguishes 'nothing to apply' from a decode failure"),
		Outcome, ETsRepApplyOutcome::NoChangedProperties);
	return true;
}

// The three ways a payload can *look* like an empty delta without being one. Each must stay a
// failure: treating any of them as a no-op acknowledges the packet and discards real data, and
// bypasses the resend path that would have recovered it.

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEmptyDelta_UninitializedArchiveIsNotAnEmptyDelta,
	"RepMultiThreads.EmptyDelta.UninitializedArchiveIsNotAnEmptyDelta",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepEmptyDelta_UninitializedArchiveIsNotAnEmptyDelta::RunTest(const FString&)
{
	// No AddNetType calls: the archive has no layout yet, which happens on the client before the
	// property set is registered. The compact mask decoder reports success for a zero-length mask
	// without consuming a bit, so every payload would otherwise decode as "nothing changed".
	FTsRepArchive Receiver;
	UObject* const TargetObject = NewObject<UTexture2D>(GetTransientPackage());
	uint8 Payload[4] = { 0xDE, 0xAD, 0xBE, 0xEF };

	FString DebugInfo;
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::NoChangedProperties;
	AddExpectedError(TEXT("SerializeFromReader applied no property"),
		EAutomationExpectedErrorFlags::Contains, 1);
	const bool bConsumed = Receiver.SerializeDataToObject(Payload, sizeof(Payload), TargetObject, DebugInfo, false, &Outcome);

	TestFalse(TEXT("A payload decoded against an empty archive is rejected"), bConsumed);
	TestEqual(TEXT("Reported as a decode failure so the resend path engages"),
		Outcome, ETsRepApplyOutcome::DecodeFailed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEmptyDelta_TrailingDataAfterZeroMaskIsRejected,
	"RepMultiThreads.EmptyDelta.TrailingDataAfterZeroMaskIsRejected",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepEmptyDelta_TrailingDataAfterZeroMaskIsRejected::RunTest(const FString&)
{
	// Byte 0 decodes as a valid zero mask for this one-property archive, but three more bytes
	// follow. That is a payload written against a different layout, not an empty delta.
	FTsRepArchive Receiver;
	Receiver.AddNetType(TEXT("SomeFlag"), NS_Bool, Reliable_All);

	UObject* const TargetObject = NewObject<UTexture2D>(GetTransientPackage());
	uint8 Payload[4] = { 0x00, 0x11, 0x22, 0x33 };

	FString DebugInfo;
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::NoChangedProperties;
	AddExpectedError(TEXT("SerializeFromReader applied no property"),
		EAutomationExpectedErrorFlags::Contains, 1);
	const bool bConsumed = Receiver.SerializeDataToObject(Payload, sizeof(Payload), TargetObject, DebugInfo, false, &Outcome);

	TestFalse(TEXT("A zero mask followed by unread content is rejected"), bConsumed);
	TestEqual(TEXT("Reported as a decode failure, not an empty delta"),
		Outcome, ETsRepApplyOutcome::DecodeFailed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEmptyDelta_ZeroLengthPayloadReportsDecodeFailure,
	"RepMultiThreads.EmptyDelta.ZeroLengthPayloadReportsDecodeFailure",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepEmptyDelta_ZeroLengthPayloadReportsDecodeFailure::RunTest(const FString&)
{
	// A zero-length payload never reaches the reader, so the reported outcome has to agree with the
	// false return rather than defaulting to the one outcome that means success.
	FTsRepArchive Receiver;
	Receiver.AddNetType(TEXT("SomeFlag"), NS_Bool, Reliable_All);

	UObject* const TargetObject = NewObject<UTexture2D>(GetTransientPackage());
	uint8 Unused = 0x00;

	FString DebugInfo;
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::NoChangedProperties;
	const bool bConsumed = Receiver.SerializeDataToObject(&Unused, 0, TargetObject, DebugInfo, false, &Outcome);

	TestFalse(TEXT("A zero-length payload is not consumed"), bConsumed);
	TestEqual(TEXT("Outcome agrees with the false return"),
		Outcome, ETsRepApplyOutcome::DecodeFailed);
	return true;
}

// Partial application: a scalar applies and a later NS_Object reference is deferred in the same
// payload. bReadSomething is true, so the packet is legitimately consumed - but the object is NOT
// fully in sync, and the outcome must say so. RepMultiThreads.ObjectReference.UnresolvedReliableReplay cannot
// catch this: it declares a single NS_Object, so nothing ever applies alongside the deferral.

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEmptyDelta_PartialApplyReportsDeferredReference,
	"RepMultiThreads.EmptyDelta.PartialApplyReportsDeferredReference",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepEmptyDelta_PartialApplyReportsDeferredReference::RunTest(const FString&)
{
	const FString ScalarKey = TEXT("SomeFlag");
	const FString ObjectKey = TEXT("SubActor1");
	constexpr uint64 TargetObjectId = 0x12345678ull;

	// Scalar first so it applies before the reference is even read - the ordering that makes a
	// loop-local deferral flag lose the information.
	FTsRepArchive Sender;
	Sender.AddNetType(ScalarKey, NS_Bool, Reliable_All);
	Sender.AddNetType(ObjectKey, NS_Object, Reliable_All);
	Sender.PushBool(ScalarKey, true);
	TestTrue(TEXT("Sender accepts the object reference"), Sender.PushObject(ObjectKey, TargetObjectId));

	FBitWriter Writer(1024, true);
	FString WriteDebug;
	TestTrue(TEXT("Wire payload was produced"), Sender.WriteFullData(Writer, true, WriteDebug));
	TestFalse(TEXT("Writer is not in an error state"), Writer.IsError());

	FTsRepArchive Receiver;
	Receiver.AddNetType(ScalarKey, NS_Bool, Reliable_All);
	Receiver.AddNetType(ObjectKey, NS_Object, Reliable_All);

	UObject* const ReceiverObject = NewObject<UTexture2D>(GetTransientPackage());
	int32 ScalarApplyCalls = 0;

	const FTsRepScalarApplyDelegate PreviousApplyDelegate = GTsRepScalarApplyDelegate;
	GTsRepScalarApplyDelegate.BindLambda(
		[&](UObject* InOwner, const FString& InKey, ETsNetSerializationParamType InType, const void* InValue, int32 InSize)
		{
			if (InOwner != ReceiverObject || InKey != ScalarKey || !InValue)
			{
				return false;
			}
			++ScalarApplyCalls;
			return true;
		});

	// Never resolves, so the reference stays deferred for the whole payload.
	GTsRepObjectReferenceResolverTestDelegate.BindLambda(
		[](uint64, UObject*) -> UObject* { return nullptr; });

	FString DebugInfo;
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::Applied;
	const bool bConsumed = Receiver.SerializeDataToObject(
		Writer.GetData(), Writer.GetNumBytes(), ReceiverObject, DebugInfo, false, &Outcome);

	TestEqual(TEXT("The scalar was applied"), ScalarApplyCalls, 1);
	// Still consumed: returning false would skip ProcessObjDataAcknowledgement, which is what
	// notices the deferred property never acked and asks the server to rebuild reliable state.
	TestTrue(TEXT("The payload is still reported as consumed"), bConsumed);
	TestEqual(TEXT("Outcome reports the deferred reference instead of a clean Applied"),
		Outcome, ETsRepApplyOutcome::AppliedWithDeferredReferences);
	TestTrue(TEXT("The deferred reference is tracked as pending for a later retry"),
		Receiver.HasPendingObjectReferenceForTest(ObjectKey));
	TestFalse(TEXT("The deferred reference is not marked applied/ack-eligible"),
		Receiver.HasAppliedObjectReferenceForTest(ObjectKey));

	GTsRepObjectReferenceResolverTestDelegate.Unbind();
	GTsRepScalarApplyDelegate = PreviousApplyDelegate;
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
