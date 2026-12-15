// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"

#include "TsRepRPCArrayTestObject.generated.h"

USTRUCT()
struct FTsRepPackedArrayTestValue
{
	GENERATED_BODY()

	FTsRepPackedArrayTestValue() = default;

	FTsRepPackedArrayTestValue(const uint8 InValue, const bool bInFlag)
		: Value(InValue)
		, bFlag(bInFlag)
	{
	}

	UPROPERTY()
	uint8 Value = 0;

	UPROPERTY()
	bool bFlag = false;

	bool NetSerialize(FArchive& Ar, UPackageMap*, bool& bOutSuccess)
	{
		// The production writer is an FBitWriter, so the bounded reader must preserve
		// the persistent-archive flag or serializers may select different wire layouts.
		if (!Ar.IsPersistent())
		{
			bOutSuccess = false;
			return false;
		}

		uint32 SerializedValue = Value;
		Ar.SerializeInt(SerializedValue, 32);

		uint8 SerializedFlag = bFlag ? 1 : 0;
		Ar.SerializeBits(&SerializedFlag, 1);
		if (Ar.IsLoading())
		{
			Value = static_cast<uint8>(SerializedValue);
			bFlag = SerializedFlag != 0;
		}

		bOutSuccess = !Ar.IsError();
		return bOutSuccess;
	}

	bool operator==(const FTsRepPackedArrayTestValue& Other) const
	{
		return Value == Other.Value && bFlag == Other.bFlag;
	}
};

template<>
struct TStructOpsTypeTraits<FTsRepPackedArrayTestValue> : TStructOpsTypeTraitsBase2<FTsRepPackedArrayTestValue>
{
	enum
	{
		WithNetSerializer = true,
		WithIdenticalViaEquality = true,
	};
};

UCLASS()
class UTsRepRPCArrayTestObject : public UObject
{
	GENERATED_BODY()

public:
	UFUNCTION(Client, Reliable)
	void ClientReceiveNonNumericArrays(
		const TArray<FString>& Strings,
		const TArray<FVector>& Vectors,
		const TArray<FVector2D>& Vector2Ds,
		const TArray<FTsRepPackedArrayTestValue>& PackedValues,
		int32 TailSentinel);

	void ClientReceiveNonNumericArrays_Implementation(
		const TArray<FString>& Strings,
		const TArray<FVector>& Vectors,
		const TArray<FVector2D>& Vector2Ds,
		const TArray<FTsRepPackedArrayTestValue>& PackedValues,
		const int32 TailSentinel)
	{
		CaptureNonNumericArrays(Strings, Vectors, Vector2Ds, PackedValues, TailSentinel);
	}

	UFUNCTION(Server, Reliable)
	void ServerReceiveNonNumericArrays(
		const TArray<FString>& Strings,
		const TArray<FVector>& Vectors,
		const TArray<FVector2D>& Vector2Ds,
		const TArray<FTsRepPackedArrayTestValue>& PackedValues,
		int32 TailSentinel);

	void ServerReceiveNonNumericArrays_Implementation(
		const TArray<FString>& Strings,
		const TArray<FVector>& Vectors,
		const TArray<FVector2D>& Vector2Ds,
		const TArray<FTsRepPackedArrayTestValue>& PackedValues,
		const int32 TailSentinel)
	{
		CaptureNonNumericArrays(Strings, Vectors, Vector2Ds, PackedValues, TailSentinel);
	}

	UFUNCTION(Client, Reliable)
	void ClientReceiveStringArrayOnly(const TArray<FString>& Strings);

	void ClientReceiveStringArrayOnly_Implementation(const TArray<FString>& Strings)
	{
		bWasCalled = true;
		ReceivedStrings = Strings;
	}

	// A zero-argument net RPC is a header-only frame on the wire. Returning false for that frame
	// made every reliable zero-arg RPC permanently unacknowledgeable (ServerInitState / RPCID 3,
	// fixed in CL 85152), so it is exercised end-to-end here and not only at the header-parse level.
	// Declared Client rather than Server because LocalObjectExec only demands FUNC_NetServer while
	// IsRunningDedicatedServer() is true, and these tests run in the editor.
	UFUNCTION(Client, Reliable)
	void ClientReceiveNoArguments();

	void ClientReceiveNoArguments_Implementation()
	{
		bWasCalled = true;
		++NoArgumentCallCount;
	}

	UFUNCTION(Server, Reliable)
	void ServerReceiveStringArrayOnly(const TArray<FString>& Strings);

	void ServerReceiveStringArrayOnly_Implementation(const TArray<FString>& Strings)
	{
		bWasCalled = true;
		ReceivedStrings = Strings;
	}

	UFUNCTION(Client, Reliable)
	void ClientReceivePackedArrayOnly(const TArray<FTsRepPackedArrayTestValue>& PackedValues);

	void ClientReceivePackedArrayOnly_Implementation(const TArray<FTsRepPackedArrayTestValue>& PackedValues)
	{
		bWasCalled = true;
		ReceivedPackedValues = PackedValues;
	}

	UFUNCTION(Server, Reliable)
	void ServerReceivePackedArrayOnly(const TArray<FTsRepPackedArrayTestValue>& PackedValues);

	void ServerReceivePackedArrayOnly_Implementation(const TArray<FTsRepPackedArrayTestValue>& PackedValues)
	{
		bWasCalled = true;
		ReceivedPackedValues = PackedValues;
	}

	void CaptureNonNumericArrays(
		const TArray<FString>& Strings,
		const TArray<FVector>& Vectors,
		const TArray<FVector2D>& Vector2Ds,
		const TArray<FTsRepPackedArrayTestValue>& PackedValues,
		const int32 TailSentinel)
	{
		bWasCalled = true;
		ReceivedStrings = Strings;
		ReceivedVectors = Vectors;
		ReceivedVector2Ds = Vector2Ds;
		ReceivedPackedValues = PackedValues;
		ReceivedTailSentinel = TailSentinel;
	}

	void ResetCapture()
	{
		bWasCalled = false;
		NoArgumentCallCount = 0;
		ReceivedStrings.Reset();
		ReceivedVectors.Reset();
		ReceivedVector2Ds.Reset();
		ReceivedPackedValues.Reset();
		ReceivedTailSentinel = 0;
	}

	bool bWasCalled = false;
	int32 NoArgumentCallCount = 0;
	TArray<FString> ReceivedStrings;
	TArray<FVector> ReceivedVectors;
	TArray<FVector2D> ReceivedVector2Ds;
	TArray<FTsRepPackedArrayTestValue> ReceivedPackedValues;
	int32 ReceivedTailSentinel = 0;
};
