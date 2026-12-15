// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "RepUtils.h"
#include "Tests/TsRepRPCArrayTestObject.h"
#include "TsRep.h"
#include "TsRepRPCArchive.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace
{
	void DestroyTestParameterValues(const UFunction* Function, void* Data)
	{
		if (!Function || !Data)
		{
			return;
		}

		for (const FProperty* Property = Function->PropertyLink; Property; Property = Property->PropertyLinkNext)
		{
			if (Property->HasAnyPropertyFlags(CPF_Parm) &&
				!Property->HasAnyPropertyFlags(CPF_IsPlainOldData | CPF_NoDestructor))
			{
				Property->DestroyValue_InContainer(Data);
			}
		}
	}

	FName GetNonNumericArraysFunctionName()
	{
		return IsRunningDedicatedServer()
			? GET_FUNCTION_NAME_CHECKED(UTsRepRPCArrayTestObject, ServerReceiveNonNumericArrays)
			: GET_FUNCTION_NAME_CHECKED(UTsRepRPCArrayTestObject, ClientReceiveNonNumericArrays);
	}

	FName GetStringArrayFunctionName()
	{
		return IsRunningDedicatedServer()
			? GET_FUNCTION_NAME_CHECKED(UTsRepRPCArrayTestObject, ServerReceiveStringArrayOnly)
			: GET_FUNCTION_NAME_CHECKED(UTsRepRPCArrayTestObject, ClientReceiveStringArrayOnly);
	}

	FName GetPackedArrayFunctionName()
	{
		return IsRunningDedicatedServer()
			? GET_FUNCTION_NAME_CHECKED(UTsRepRPCArrayTestObject, ServerReceivePackedArrayOnly)
			: GET_FUNCTION_NAME_CHECKED(UTsRepRPCArrayTestObject, ClientReceivePackedArrayOnly);
	}

	struct FScopedRPCParameterBlock
	{
		explicit FScopedRPCParameterBlock(UFunction* InFunction)
			: Function(InFunction)
		{
			if (Function && Function->PropertiesSize > 0)
			{
				Data = static_cast<uint8*>(FMemory::Malloc(Function->PropertiesSize, Function->GetMinAlignment()));
				Function->InitializeStruct(Data);
			}
		}

		~FScopedRPCParameterBlock()
		{
			if (Data)
			{
				DestroyTestParameterValues(Function, Data);
				FMemory::Free(Data);
			}
		}

		UFunction* Function = nullptr;
		uint8* Data = nullptr;
	};

	template<typename ElementType>
	bool CopyArrayParameter(
		UFunction* Function,
		uint8* ParameterData,
		const FName ParameterName,
		const TArray<ElementType>& Value)
	{
		const FArrayProperty* ArrayProperty = FindFProperty<FArrayProperty>(Function, ParameterName);
		if (!ArrayProperty)
		{
			return false;
		}
		ArrayProperty->CopyCompleteValue(
			ArrayProperty->ContainerPtrToValuePtr<void>(ParameterData),
			&Value);
		return true;
	}

	bool BuildPayload(
		UTsRepRPCArrayTestObject* Object,
		const TArray<FString>& Strings,
		const TArray<FVector>& Vectors,
		const TArray<FVector2D>& Vector2Ds,
		const TArray<FTsRepPackedArrayTestValue>& PackedValues,
		const int32 TailSentinel,
		TArray<uint8>& OutPayload,
		uint16& OutMsgId)
	{
		OutPayload.Reset();
		OutMsgId = 0;
		if (!Object)
		{
			return false;
		}

		UFunction* Function = Object->FindFunction(GetNonNumericArraysFunctionName());
		if (!Function)
		{
			return false;
		}

		FScopedRPCParameterBlock ParameterBlock(Function);
		if (!ParameterBlock.Data ||
			!CopyArrayParameter(Function, ParameterBlock.Data, TEXT("Strings"), Strings) ||
			!CopyArrayParameter(Function, ParameterBlock.Data, TEXT("Vectors"), Vectors) ||
			!CopyArrayParameter(Function, ParameterBlock.Data, TEXT("Vector2Ds"), Vector2Ds) ||
			!CopyArrayParameter(Function, ParameterBlock.Data, TEXT("PackedValues"), PackedValues))
		{
			return false;
		}

		const FIntProperty* TailProperty = FindFProperty<FIntProperty>(Function, TEXT("TailSentinel"));
		if (!TailProperty)
		{
			return false;
		}
		TailProperty->SetPropertyValue_InContainer(ParameterBlock.Data, TailSentinel);

		FTsRepWriter Writer;
		TArray<FTsRepNetGUIDPairData> NetGUIDs;
		FTsRepRPC::SerializeRPCPropertiesForTest(
			Function, ParameterBlock.Data, Writer, nullptr, nullptr, NetGUIDs);
		OutPayload.Append(Writer.GetBuffer(), Writer.GetDataSize());

		bool bFoundMsgId = false;
		OutMsgId = FTsRepUtils::GetRPCFunctionIndex(Object, Function, bFoundMsgId);
		return bFoundMsgId && OutPayload.Num() > 0;
	}

	template<typename ElementType>
	bool BuildSingleArrayPayload(
		UTsRepRPCArrayTestObject* Object,
		const FName FunctionName,
		const FName ParameterName,
		const TArray<ElementType>& Values,
		TArray<uint8>& OutPayload,
		uint16& OutMsgId)
	{
		OutPayload.Reset();
		OutMsgId = 0;
		if (!Object)
		{
			return false;
		}

		UFunction* Function = Object->FindFunction(FunctionName);
		if (!Function)
		{
			return false;
		}

		FScopedRPCParameterBlock ParameterBlock(Function);
		if (!ParameterBlock.Data ||
			!CopyArrayParameter(Function, ParameterBlock.Data, ParameterName, Values))
		{
			return false;
		}

		FTsRepWriter Writer;
		TArray<FTsRepNetGUIDPairData> NetGUIDs;
		FTsRepRPC::SerializeRPCPropertiesForTest(
			Function, ParameterBlock.Data, Writer, nullptr, nullptr, NetGUIDs);
		OutPayload.Append(Writer.GetBuffer(), Writer.GetDataSize());

		bool bFoundMsgId = false;
		OutMsgId = FTsRepUtils::GetRPCFunctionIndex(Object, Function, bFoundMsgId);
		return bFoundMsgId && OutPayload.Num() > 0;
	}

	void DispatchPayload(UTsRepRPCArrayTestObject* Object, const uint16 MsgId, TArray<uint8>& Payload)
	{
		FTsRepRPCArchive::LocalObjectExec(MsgId, Payload, Object, Object->GetClass());
	}

	TArray<FString> MakeStrings()
	{
		FString UnicodeString = TEXT("snow-");
		UnicodeString.AppendChar(static_cast<TCHAR>(0x96EA));
		return {TEXT(""), TEXT("alpha"), MoveTemp(UnicodeString)};
	}

	TArray<FVector> MakeVectors()
	{
		return {FVector(1.25, -2.5, 3.75), FVector(-10.0, 20.0, -30.0)};
	}

	TArray<FVector2D> MakeVector2Ds()
	{
		return {FVector2D(0.5, -0.25), FVector2D(100.0, 200.0)};
	}

	TArray<FTsRepPackedArrayTestValue> MakePackedValues()
	{
		// Four six-bit elements occupy exactly 24 bits. A decoder that incorrectly rounds
		// each element to a byte will consume four bytes and corrupt the following sentinel.
		return {
			FTsRepPackedArrayTestValue(1, false),
			FTsRepPackedArrayTestValue(7, true),
			FTsRepPackedArrayTestValue(16, false),
			FTsRepPackedArrayTestValue(31, true),
		};
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRPCArchive_NonNumericArrays_RoundTrip,
	"RepMultiThreads.RPCArchive.NonNumericArrays.RoundTrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext |
	EAutomationTestFlags::ServerContext | EAutomationTestFlags::ProductFilter)
bool FTsRepRPCArchive_NonNumericArrays_RoundTrip::RunTest(const FString&)
{
	TStrongObjectPtr<UTsRepRPCArrayTestObject> Object(NewObject<UTsRepRPCArrayTestObject>());
	const TArray<FString> Strings = MakeStrings();
	const TArray<FVector> Vectors = MakeVectors();
	const TArray<FVector2D> Vector2Ds = MakeVector2Ds();
	const TArray<FTsRepPackedArrayTestValue> PackedValues = MakePackedValues();
	constexpr int32 TailSentinel = 0x12345678;

	TArray<uint8> Payload;
	uint16 MsgId = 0;
	if (!BuildPayload(Object.Get(), Strings, Vectors, Vector2Ds, PackedValues, TailSentinel, Payload, MsgId))
	{
		AddError(TEXT("Failed to build the non-numeric RPC array payload."));
		return false;
	}

	DispatchPayload(Object.Get(), MsgId, Payload);
	TestTrue(TEXT("A valid non-numeric array RPC is dispatched"), Object->bWasCalled);
	TestTrue(TEXT("FString array round-trips, including empty and Unicode strings"), Object->ReceivedStrings == Strings);
	TestTrue(TEXT("FVector array round-trips"), Object->ReceivedVectors == Vectors);
	TestTrue(TEXT("FVector2D array round-trips"), Object->ReceivedVector2Ds == Vector2Ds);
	TestTrue(TEXT("Bit-packed native struct array round-trips"), Object->ReceivedPackedValues == PackedValues);
	TestEqual(TEXT("The scalar following a bit-packed array remains aligned"), Object->ReceivedTailSentinel, TailSentinel);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRPCArchive_NonNumericArrays_EmptyRoundTrip,
	"RepMultiThreads.RPCArchive.NonNumericArrays.EmptyRoundTrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext |
	EAutomationTestFlags::ServerContext | EAutomationTestFlags::ProductFilter)
bool FTsRepRPCArchive_NonNumericArrays_EmptyRoundTrip::RunTest(const FString&)
{
	TStrongObjectPtr<UTsRepRPCArrayTestObject> Object(NewObject<UTsRepRPCArrayTestObject>());
	constexpr int32 TailSentinel = 73;
	TArray<uint8> Payload;
	uint16 MsgId = 0;
	if (!BuildPayload(Object.Get(), {}, {}, {}, {}, TailSentinel, Payload, MsgId))
	{
		AddError(TEXT("Failed to build the empty-array RPC payload."));
		return false;
	}

	DispatchPayload(Object.Get(), MsgId, Payload);
	TestTrue(TEXT("An RPC containing empty non-numeric arrays is dispatched"), Object->bWasCalled);
	TestTrue(TEXT("The decoded FString array is empty"), Object->ReceivedStrings.IsEmpty());
	TestTrue(TEXT("The decoded FVector array is empty"), Object->ReceivedVectors.IsEmpty());
	TestTrue(TEXT("The decoded FVector2D array is empty"), Object->ReceivedVector2Ds.IsEmpty());
	TestTrue(TEXT("The decoded native struct array is empty"), Object->ReceivedPackedValues.IsEmpty());
	TestEqual(TEXT("The scalar after empty arrays remains aligned"), Object->ReceivedTailSentinel, TailSentinel);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRPCArchive_NonNumericArrays_TruncatedRejected,
	"RepMultiThreads.RPCArchive.NonNumericArrays.TruncatedStringRejected",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext |
	EAutomationTestFlags::ServerContext | EAutomationTestFlags::ProductFilter)
bool FTsRepRPCArchive_NonNumericArrays_TruncatedRejected::RunTest(const FString&)
{
	TStrongObjectPtr<UTsRepRPCArrayTestObject> Object(NewObject<UTsRepRPCArrayTestObject>());
	const TArray<FString> Strings = MakeStrings();
	TArray<uint8> Payload;
	uint16 MsgId = 0;
	if (!BuildSingleArrayPayload(
		Object.Get(),
		GetStringArrayFunctionName(),
		TEXT("Strings"), Strings, Payload, MsgId))
	{
		AddError(TEXT("Failed to build the string-array truncation payload."));
		return false;
	}

	TArray<uint8> TruncatedPayload = Payload;
	DispatchPayload(Object.Get(), MsgId, Payload);
	if (!TestTrue(TEXT("The string-array control payload is dispatched"), Object->bWasCalled) ||
		!TestTrue(TEXT("The string-array control payload round-trips"), Object->ReceivedStrings == Strings))
	{
		return false;
	}
	Object->ResetCapture();

	// This RPC contains only the string array, so removing its final byte truncates
	// the last FString body rather than an unrelated trailing scalar.
	TruncatedPayload.SetNum(TruncatedPayload.Num() - 1, EAllowShrinking::No);

	DispatchPayload(Object.Get(), MsgId, TruncatedPayload);
	TestFalse(TEXT("An RPC truncated inside an FString array is not dispatched"), Object->bWasCalled);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRPCArchive_NonNumericArrays_TruncatedPackedStructRejected,
	"RepMultiThreads.RPCArchive.NonNumericArrays.TruncatedPackedStructRejected",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext |
	EAutomationTestFlags::ServerContext | EAutomationTestFlags::ProductFilter)
bool FTsRepRPCArchive_NonNumericArrays_TruncatedPackedStructRejected::RunTest(const FString&)
{
	TStrongObjectPtr<UTsRepRPCArrayTestObject> Object(NewObject<UTsRepRPCArrayTestObject>());
	const TArray<FTsRepPackedArrayTestValue> PackedValues = MakePackedValues();
	TArray<uint8> Payload;
	uint16 MsgId = 0;
	if (!BuildSingleArrayPayload(
		Object.Get(),
		GetPackedArrayFunctionName(),
		TEXT("PackedValues"), PackedValues, Payload, MsgId))
	{
		AddError(TEXT("Failed to build the packed-struct truncation payload."));
		return false;
	}

	TArray<uint8> TruncatedPayload = Payload;
	DispatchPayload(Object.Get(), MsgId, Payload);
	if (!TestTrue(TEXT("The packed-struct control payload is dispatched"), Object->bWasCalled) ||
		!TestTrue(TEXT("The packed-struct control payload round-trips"), Object->ReceivedPackedValues == PackedValues))
	{
		return false;
	}
	Object->ResetCapture();

	// Four six-bit values occupy three bytes. Since the packed array is the only
	// parameter, dropping one byte necessarily truncates its shared bitstream.
	TruncatedPayload.SetNum(TruncatedPayload.Num() - 1, EAllowShrinking::No);
	DispatchPayload(Object.Get(), MsgId, TruncatedPayload);
	TestFalse(TEXT("An RPC truncated inside a packed native-struct array is not dispatched"), Object->bWasCalled);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRPCArchive_NonNumericArrays_AllocationLimitRejected,
	"RepMultiThreads.RPCArchive.NonNumericArrays.AllocationLimitRejected",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext |
	EAutomationTestFlags::ServerContext | EAutomationTestFlags::ProductFilter)
bool FTsRepRPCArchive_NonNumericArrays_AllocationLimitRejected::RunTest(const FString&)
{
	TStrongObjectPtr<UTsRepRPCArrayTestObject> Object(NewObject<UTsRepRPCArrayTestObject>());
	const TArray<FString> ControlStrings = MakeStrings();
	TArray<uint8> ControlPayload;
	uint16 MsgId = 0;
	if (!BuildSingleArrayPayload(
		Object.Get(),
		GetStringArrayFunctionName(),
		TEXT("Strings"), ControlStrings, ControlPayload, MsgId))
	{
		AddError(TEXT("Failed to build the allocation-limit control payload."));
		return false;
	}
	DispatchPayload(Object.Get(), MsgId, ControlPayload);
	if (!TestTrue(TEXT("The allocation-limit control payload is dispatched"), Object->bWasCalled))
	{
		return false;
	}
	Object->ResetCapture();

	// 512 elements are well below the wire's uint16 count range. Their FString
	// headers fit in the 64-KiB budget, but their decoded character storage does
	// not, proving the dynamic-allocation accounting rather than an element cap.
	TArray<FString> OversizedStrings;
	OversizedStrings.Init(FString::ChrN(64, TEXT('x')), 512);

	TArray<uint8> Payload;
	if (!BuildSingleArrayPayload(
		Object.Get(),
		GetStringArrayFunctionName(),
		TEXT("Strings"), OversizedStrings, Payload, MsgId))
	{
		AddError(TEXT("Failed to build the allocation-limit RPC payload."));
		return false;
	}

	DispatchPayload(Object.Get(), MsgId, Payload);
	TestFalse(TEXT("An RPC exceeding the decoded array allocation budget is not dispatched"), Object->bWasCalled);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
