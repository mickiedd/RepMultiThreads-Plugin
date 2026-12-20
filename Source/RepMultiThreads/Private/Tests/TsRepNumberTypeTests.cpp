// Copyright 2026 Mickie Zhou. All Rights Reserved.

// TsRepNumberTypeTests.cpp
// Automation tests for GetNumberTypeActualSize().
//
// Run via Session Frontend:  Automation > RepMultiThreads.NumberType.*
// Console shortcut:          Automation RunTests RepMultiThreads.NumberType

#include "Misc/AutomationTest.h"
#include "UObject/Package.h"
#include "Engine/Texture2D.h"
#include "TsRepArchive.h"

#if WITH_DEV_AUTOMATION_TESTS

// Forward-declare the free function (not exported via header).
extern int32 GetNumberTypeActualSize(FTsRepNumberData& OutNumberData);

namespace
{
	FTsRepNumberData MakeInput(double Value)
	{
		return FTsRepNumberData(Tn_Double, Value);
	}

	int32 ExpectedSize(int32 PayloadBytes)
	{
		return static_cast<int32>(sizeof(ETsRepNumberDataType)) + PayloadBytes;
	}

	// SerializeDataToObject receives the archive payload after the object envelope has already been
	// removed. For a one-property archive, Pos 1 is a dense-mode bit plus one changed-property bit;
	// Pos 2 is the number's UInt64/size-header flag; Pos 3 starts with the number type tag.
	void WriteSingleChangedNumberPayload(FBitWriter& Writer, const bool bHasSizeHeader,
		const uint16 DeclaredTotalBytes, const uint8 TypeTag, const int32 ValueBytes)
	{
		Writer.WriteBit(0u); // Dense changed-property mask.
		Writer.WriteBit(1u); // Property index 0 changed.

		Writer.WriteBit(bHasSizeHeader ? 1u : 0u);
		if (bHasSizeHeader)
		{
			uint16 MutableSize = DeclaredTotalBytes;
			Writer << MutableSize;
		}

		uint8 MutableTag = TypeTag;
		Writer << MutableTag;
		for (int32 Index = 0; Index < ValueBytes; ++Index)
		{
			uint8 Zero = 0;
			Writer << Zero;
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_SmallPositiveInt,
	"RepMultiThreads.NumberType.SmallPositiveInt",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_SmallPositiveInt::RunTest(const FString&)
{
	{
		FTsRepNumberData D = MakeInput(1.0);
		const int32 Size = GetNumberTypeActualSize(D);
		TestEqual(TEXT("Type: 1.0 -> Tn_Uint8"), D.Type, Tn_Uint8);
		TestEqual(TEXT("Size: 1.0 -> 2 bytes total"), Size, ExpectedSize(1));
	}
	{
		FTsRepNumberData D = MakeInput(255.0);
		const int32 Size = GetNumberTypeActualSize(D);
		TestEqual(TEXT("Type: 255.0 -> Tn_Uint8"), D.Type, Tn_Uint8);
		TestEqual(TEXT("Size: 255.0 -> 2 bytes total"), Size, ExpectedSize(1));
	}
	{
		FTsRepNumberData D = MakeInput(256.0);
		const int32 Size = GetNumberTypeActualSize(D);
		TestEqual(TEXT("Type: 256.0 -> Tn_Uint16"), D.Type, Tn_Uint16);
		TestEqual(TEXT("Size: 256.0 -> 3 bytes total"), Size, ExpectedSize(2));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_LargePositiveInt,
	"RepMultiThreads.NumberType.LargePositiveInt",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_LargePositiveInt::RunTest(const FString&)
{
	for (double Value : {65536.0, 1000000.0, 2147483647.0})
	{
		FTsRepNumberData D = MakeInput(Value);
		TestEqual(TEXT("Fixed width avoids the uint16 length field"), GetNumberTypeActualSize(D), ExpectedSize(4));
		TestEqual(TEXT("Largest positive signed values"), D.Type, Tn_Int32);
		TestEqual(TEXT("Preserves exact integer"), D.DoubleValue, Value);
	}
	{
		FTsRepNumberData D = MakeInput(2147483648.0);
		TestEqual(TEXT("Unsigned value uses four bytes"), GetNumberTypeActualSize(D), ExpectedSize(4));
		TestEqual(TEXT("Unsigned value outside signed range"), D.Type, Tn_Uint32);
	}
	{
		const double V = 4294967296.0; // 2^32
		FTsRepNumberData D = MakeInput(V);
		const int32 Size = GetNumberTypeActualSize(D);
		TestEqual(TEXT("Type: 2^32 -> Tn_UInt64"), D.Type, Tn_UInt64);
		TestEqual(TEXT("Size: 2^32 -> 6 bytes total"), Size, ExpectedSize(5));
	}
	{
		const double V = 9007199254740992.0; // 2^53
		FTsRepNumberData D = MakeInput(V);
		const int32 Size = GetNumberTypeActualSize(D);
		TestEqual(TEXT("Type: 2^53 -> Tn_UInt64"), D.Type, Tn_UInt64);
		TestEqual(TEXT("Size: 2^53 -> 8 bytes total"), Size, ExpectedSize(7));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_NegativeInt16,
	"RepMultiThreads.NumberType.NegativeInt16",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_NegativeInt16::RunTest(const FString&)
{
	{
		FTsRepNumberData D = MakeInput(-1.0);
		const int32 Size = GetNumberTypeActualSize(D);
		TestEqual(TEXT("Type: -1 -> Tn_Int8"), D.Type, Tn_Int8);
		TestEqual(TEXT("Size: -1 -> 2 bytes"), Size, ExpectedSize(sizeof(int8)));
	}
	{
		FTsRepNumberData D = MakeInput(-32768.0);
		const int32 Size = GetNumberTypeActualSize(D);
		TestEqual(TEXT("Type: INT16_MIN -> Tn_Int16"), D.Type, Tn_Int16);
		TestEqual(TEXT("Size: INT16_MIN -> 3 bytes"), Size, ExpectedSize(sizeof(int16)));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_NegativeBoundaries,
	"RepMultiThreads.NumberType.NegativeBoundaries",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_NegativeBoundaries::RunTest(const FString&)
{
	for (int32 Value : { -128, -129, -32768, -32769, MIN_int32 })
	{
		FTsRepNumberData D = MakeInput(Value);
		const int32 Size = GetNumberTypeActualSize(D);
		const FString Label = FString::FromInt(Value);
		TestEqual(*Label, D.Type, Value >= -128 ? Tn_Int8 : Value >= -32768 ? Tn_Int16 : Tn_Int32);
		TestEqual(*Label, Size, ExpectedSize(Value >= -128 ? 1 : Value >= -32768 ? 2 : 4));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_LargeNegativeInt,
	"RepMultiThreads.NumberType.LargeNegativeInt",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_LargeNegativeInt::RunTest(const FString&)
{
	const double V = -3000000001.0;
	FTsRepNumberData D = MakeInput(V);
	const int32 Size = GetNumberTypeActualSize(D);
	TestEqual(TEXT("Type: large-negative -> Tn_Double"), D.Type, Tn_Double);
	TestEqual(TEXT("Size: large-negative -> 9 bytes total"), Size, ExpectedSize(sizeof(double)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_Float,
	"RepMultiThreads.NumberType.Float",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_Float::RunTest(const FString&)
{
	const double V = static_cast<double>(3.14f);
	FTsRepNumberData D = MakeInput(V);
	const int32 Size = GetNumberTypeActualSize(D);
	TestEqual(TEXT("Type: 3.14 -> Tn_Float"), D.Type, Tn_Float);
	TestEqual(TEXT("Size: 3.14 -> 5 bytes total"), Size, ExpectedSize(sizeof(float)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_HighPrecisionDouble,
	"RepMultiThreads.NumberType.HighPrecisionDouble",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_HighPrecisionDouble::RunTest(const FString&)
{
	const double V = 1234567.890123;
	FTsRepNumberData D = MakeInput(V);
	const int32 Size = GetNumberTypeActualSize(D);
	TestEqual(TEXT("Type: large fractional -> Tn_Double"), D.Type, Tn_Double);
	TestEqual(TEXT("Size: large fractional -> 9 bytes total"), Size, ExpectedSize(sizeof(double)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_Zero,
	"RepMultiThreads.NumberType.Zero",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_Zero::RunTest(const FString&)
{
	FTsRepNumberData D = MakeInput(0.0);
	const int32 Size = GetNumberTypeActualSize(D);
	TestEqual(TEXT("Type: 0.0 -> Tn_Int8"), D.Type, Tn_Int8);
	TestEqual(TEXT("Size: 0.0 -> 2 bytes total"), Size, ExpectedSize(sizeof(int8)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_BandwidthSavings,
	"RepMultiThreads.NumberType.BandwidthSavings",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_BandwidthSavings::RunTest(const FString&)
{
	const int32 DoubleSize = ExpectedSize(sizeof(double));

	struct FCase
	{
		double Value;
		const TCHAR* Label;
	};

	const FCase Cases[] = {
		{1.0, TEXT("1")},
		{255.0, TEXT("255")},
		{256.0, TEXT("256")},
		{65535.0, TEXT("65535")},
		{65536.0, TEXT("65536")},
		{1000000.0, TEXT("1000000")},
		{0.0, TEXT("0")},
		{-1.0, TEXT("-1")},
		{-2147483648.0, TEXT("INT32_MIN")},
		{static_cast<double>(3.14f), TEXT("3.14f")},
	};

	for (const FCase& C : Cases)
	{
		FTsRepNumberData D = MakeInput(C.Value);
		const int32 Size = GetNumberTypeActualSize(D);
		TestTrue(FString::Printf(TEXT("Bandwidth: %s (%d bytes) <= Double (%d bytes)"), C.Label, Size, DoubleSize), Size <= DoubleSize);
		TestEqual(FString::Printf(TEXT("Value preserved: %s"), C.Label), D.DoubleValue, C.Value);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_UnknownFixedSizeTagFailsClosed,
	"RepMultiThreads.NumberType.Decode.UnknownFixedSizeTagFailsClosed",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_UnknownFixedSizeTagFailsClosed::RunTest(const FString&)
{
	FTsRepArchive Receiver;
	Receiver.AddNetType(TEXT("Number"), NS_Number, Reliable_All);

	FBitWriter Writer(128, true);
	WriteSingleChangedNumberPayload(Writer, false, 0, 16, 0);
	TestFalse(TEXT("Malformed payload writer stays valid"), Writer.IsError());
	TestEqual(TEXT("Tag-16 payload has the expected meaningful bit count"), Writer.GetNumBits(), static_cast<int64>(11));
	TestEqual(TEXT("Tag-16 payload rounds to two bytes"), Writer.GetNumBytes(), static_cast<int64>(2));
	TestEqual(TEXT("Tag-16 payload byte 0 matches the one-property wire layout"), Writer.GetData()[0], static_cast<uint8>(0x82));
	TestEqual(TEXT("Tag-16 payload byte 1 is padding"), Writer.GetData()[1], static_cast<uint8>(0x00));

	UObject* const TargetObject = NewObject<UTexture2D>(GetTransientPackage());
	FString DebugInfo;
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::Applied;
	AddExpectedError(TEXT("NS_Number type tag 16 is unknown"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("SerializeFromReader applied no property"), EAutomationExpectedErrorFlags::Contains, 1);
	const bool bConsumed = Receiver.SerializeDataToObject(
		Writer.GetData(), static_cast<uint32>(Writer.GetNumBytes()), TargetObject, DebugInfo, false, &Outcome);

	TestFalse(TEXT("Unknown fixed-size number tag is rejected without asserting"), bConsumed);
	TestEqual(TEXT("Unknown fixed-size number tag reports a decode failure"), Outcome, ETsRepApplyOutcome::DecodeFailed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_UInt64WithoutSizeHeaderFailsClosed,
	"RepMultiThreads.NumberType.Decode.UInt64WithoutSizeHeaderFailsClosed",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_UInt64WithoutSizeHeaderFailsClosed::RunTest(const FString&)
{
	FTsRepArchive Receiver;
	Receiver.AddNetType(TEXT("Number"), NS_Number, Reliable_All);

	FBitWriter Writer(128, true);
	WriteSingleChangedNumberPayload(Writer, false, 0, static_cast<uint8>(Tn_UInt64), 0);
	TestFalse(TEXT("Malformed payload writer stays valid"), Writer.IsError());

	UObject* const TargetObject = NewObject<UTexture2D>(GetTransientPackage());
	FString DebugInfo;
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::Applied;
	AddExpectedError(TEXT("NS_Number protocol mismatch"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("SerializeFromReader applied no property"), EAutomationExpectedErrorFlags::Contains, 1);
	const bool bConsumed = Receiver.SerializeDataToObject(
		Writer.GetData(), static_cast<uint32>(Writer.GetNumBytes()), TargetObject, DebugInfo, false, &Outcome);

	TestFalse(TEXT("UInt64 tag without a size header is rejected without asserting"), bConsumed);
	TestEqual(TEXT("UInt64 tag without a size header reports a decode failure"), Outcome, ETsRepApplyOutcome::DecodeFailed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_SizeHeaderRequiresUInt64Tag,
	"RepMultiThreads.NumberType.Decode.SizeHeaderRequiresUInt64Tag",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_SizeHeaderRequiresUInt64Tag::RunTest(const FString&)
{
	FTsRepArchive Receiver;
	Receiver.AddNetType(TEXT("Number"), NS_Number, Reliable_All);

	FBitWriter Writer(128, true);
	// The declared total is one tag byte plus one value byte, but tag 16 is not Tn_UInt64.
	WriteSingleChangedNumberPayload(Writer, true, 2, 16, 1);
	TestFalse(TEXT("Malformed payload writer stays valid"), Writer.IsError());

	UObject* const TargetObject = NewObject<UTexture2D>(GetTransientPackage());
	FString DebugInfo;
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::Applied;
	AddExpectedError(TEXT("NS_Number protocol mismatch"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("SerializeFromReader applied no property"), EAutomationExpectedErrorFlags::Contains, 1);
	const bool bConsumed = Receiver.SerializeDataToObject(
		Writer.GetData(), static_cast<uint32>(Writer.GetNumBytes()), TargetObject, DebugInfo, false, &Outcome);

	TestFalse(TEXT("A size header paired with an unknown tag is rejected without asserting"), bConsumed);
	TestEqual(TEXT("A size-header/tag mismatch reports a decode failure"), Outcome, ETsRepApplyOutcome::DecodeFailed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_UInt64HeaderWithoutValueFailsClosed,
	"RepMultiThreads.NumberType.Decode.UInt64HeaderWithoutValueFailsClosed",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_UInt64HeaderWithoutValueFailsClosed::RunTest(const FString&)
{
	FTsRepArchive Receiver;
	Receiver.AddNetType(TEXT("Number"), NS_Number, Reliable_All);

	FBitWriter Writer(128, true);
	// The total-size header includes only the tag byte, leaving no UInt64 value bits.
	WriteSingleChangedNumberPayload(Writer, true, 1, static_cast<uint8>(Tn_UInt64), 0);
	TestFalse(TEXT("Malformed payload writer stays valid"), Writer.IsError());

	UObject* const TargetObject = NewObject<UTexture2D>(GetTransientPackage());
	FString DebugInfo;
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::Applied;
	AddExpectedError(TEXT("NS_Number Tn_UInt64 size header out of range"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("SerializeFromReader applied no property"), EAutomationExpectedErrorFlags::Contains, 1);
	const bool bConsumed = Receiver.SerializeDataToObject(
		Writer.GetData(), static_cast<uint32>(Writer.GetNumBytes()), TargetObject, DebugInfo, false, &Outcome);

	TestFalse(TEXT("UInt64 header without value bytes is rejected without asserting"), bConsumed);
	TestEqual(TEXT("Invalid UInt64 size header reports a decode failure"), Outcome, ETsRepApplyOutcome::DecodeFailed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_ZeroIsValidReliableValue,
	"RepMultiThreads.NumberType.ReliableValue.Zero",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_ZeroIsValidReliableValue::RunTest(const FString&)
{
	FTsRepArchive Receiver;
	Receiver.AddNetType(TEXT("SID"), NS_Number, Reliable_All);

	FBitWriter Writer(128, true);
	WriteSingleChangedNumberPayload(Writer, false, 0, static_cast<uint8>(Tn_Int8), 1);
	TestFalse(TEXT("SID=0 payload writer stays valid"), Writer.IsError());

	UObject* const TargetObject = NewObject<UTexture2D>(GetTransientPackage());
	const FTsRepScalarApplyDelegate PreviousApplyDelegate = GTsRepScalarApplyDelegate;
	GTsRepScalarApplyDelegate.BindLambda(
		[TargetObject](UObject* InOwner, const FString& InKey, ETsNetSerializationParamType InType,
			const void* InValue, int32 InSize)
		{
			return InOwner == TargetObject && InKey == TEXT("SID") &&
				InType == NS_Number && InValue != nullptr && InSize > 0;
		});

	FString DebugInfo;
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::DecodeFailed;
	const bool bConsumed = Receiver.SerializeDataToObject(
		Writer.GetData(), static_cast<uint32>(Writer.GetNumBytes()), TargetObject, DebugInfo, false, &Outcome);

	TestTrue(TEXT("Zero is consumed like any other numeric value"), bConsumed);
	TestEqual(TEXT("The payload still reports a normal application outcome"), Outcome, ETsRepApplyOutcome::Applied);
	TestTrue(TEXT("A zero value is valid for every property name"), Receiver.HasAllReliableSync(false));
	TestTrue(TEXT("Successfully applied zero leaves no outstanding property"), Receiver.GetMissSyncProperties(false).IsEmpty());

	GTsRepScalarApplyDelegate = PreviousApplyDelegate;
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_CachesValueBeforeRegistration,
	"RepMultiThreads.NumberType.PendingRegistration.ReplaysValue",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_CachesValueBeforeRegistration::RunTest(const FString&)
{
	FTsRepArchive Archive;
	// Registration and raw-value delivery arrive through separate server queues. The
	// latest value must survive when PushNumber runs before AddNetType.
	Archive.PushNumber(TEXT("SID"), 61180172.0);
	Archive.PushNumber(TEXT("SID"), 70000001.0);
	TestTrue(TEXT("An unregistered number is retained for later registration"),
		Archive.GetPropertyValueByName(TEXT("SID")).IsEmpty());

	Archive.AddNetType(TEXT("SID"), NS_Number, Reliable_All);
	TestEqual(TEXT("Registration restores the number property type"),
		Archive.GetNetType(TEXT("SID")), NS_Number);
	TestEqual(TEXT("Registration replays the pending SID value"),
		Archive.GetPropertyValueByName(TEXT("SID")), FString(TEXT("70000001.000000")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNumberType_NeverConditionStillDropsRegisteredValue,
	"RepMultiThreads.NumberType.LifetimeCondition.NeverRemainsNonReplicated",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepNumberType_NeverConditionStillDropsRegisteredValue::RunTest(const FString&)
{
	FTsRepArchive Archive;
	Archive.AddNetType(TEXT("NeverNumber"), NS_Number, Reliable_All, false, COND_Never);
	const FString InitialValue = Archive.GetPropertyValueByName(TEXT("NeverNumber"));

	Archive.PushNumber(TEXT("NeverNumber"), 70000001.0);
	TestEqual(TEXT("COND_Never keeps a registered number unchanged"),
		Archive.GetPropertyValueByName(TEXT("NeverNumber")), InitialValue);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
