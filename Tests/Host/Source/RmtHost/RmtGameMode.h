// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/GameModeBase.h"
#include "TsActorBase.h"
#include "TsGameInstanceBase.h"
#include "TsPlayerControllerBase.h"
#include "RmtGameMode.generated.h"

// Three wire bytes exercise allocator padding and real all-zero resets.
USTRUCT()
struct FRmtProbeState
{
	GENERATED_BODY()

	UPROPERTY()
	uint16 Value = 0;

	UPROPERTY()
	uint8 Tag = 0;

	bool NetSerialize(FArchive& Ar, UPackageMap*, bool& bSuccess)
	{
		Ar << Value << Tag;
		bSuccess = !Ar.IsError();
		return bSuccess;
	}
};

template<>
struct TStructOpsTypeTraits<FRmtProbeState> : TStructOpsTypeTraitsBase2<FRmtProbeState>
{
	enum { WithNetSerializer = true };
};

// Separate from the actor archives. These two values travel through the Variables worker.
UCLASS()
class URmtGameInstance : public UTsGameInstanceBase
{
	GENERATED_BODY()

public:
	virtual bool ExecuteDelegate(const FString& Key, void* Value, ETsNetSerializationParamType Type, int32 DataSize) override;
	int32 LocalSlot = 0;
	int32 GlobalRound = 1;
	int32 PersonalRound = 1;

	// The game instance survives non-seamless travel. Keep the old controller weak.
	TWeakObjectPtr<APlayerController> WarmupController;
	uint64 WarmupWire = 0;
	uint64 WarmupPlayer = 0;
	bool bReconnectReady = false;
};

UCLASS()
class ARmtProbe : public ATsActorBase
{
	GENERATED_BODY()

public:
	ARmtProbe(const FObjectInitializer& ObjectInitializer);
	virtual void PostActorCreated() override;
	void Advance();
	void LogPending(int32 Round, bool bOwner) const;
	void Confirm();
	bool Received(int32 Round, bool bOwner) const;
	bool CheckNotifications(int32 Round, bool bOwner) const;
	bool IsConfirmed() const { return bConfirmed; }

	// Intentionally no Replicated specifiers or DOREPLIFETIME. Only the plugin
	// can deliver these values and invoke their notification functions.
	UPROPERTY()
	int32 Slot = 0;

	UPROPERTY()
	int32 ServerOnly = 0;

	UPROPERTY()
	int32 Sequence = 0;

	UPROPERTY()
	uint64 Stamp = 0;

	UPROPERTY()
	bool bEnabled = false;

	UPROPERTY()
	FString Label;

	UPROPERTY()
	FRmtProbeState PackedState;

	UPROPERTY()
	uint16 Code = 0;

	UPROPERTY()
	int32 OwnerValue = 0;

	UPROPERTY()
	int32 ObserverValue = 0;

private:
	static void Notify(int32& Count)
	{
		check(IsInGameThread());
		++Count;
	}

	UFUNCTION()
	void OnRep_Slot() { Notify(SlotCount); }

	UFUNCTION()
	void OnRep_ServerOnly() { UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL COND_Never field received")); }

	UFUNCTION()
	void OnRep_Sequence() { Notify(SequenceCount); }

	UFUNCTION()
	void OnRep_Stamp() { Notify(StampCount); }

	UFUNCTION()
	void OnRep_bEnabled() { Notify(EnabledCount); }

	UFUNCTION()
	void OnRep_Label() { Notify(LabelCount); }

	UFUNCTION()
	void OnRep_PackedState() { Notify(PackedStateCount); }

	UFUNCTION()
	void OnRep_Code() { Notify(CodeCount); }

	UFUNCTION()
	void OnRep_OwnerValue() { Notify(OwnerCount); }

	UFUNCTION()
	void OnRep_ObserverValue() { Notify(ObserverCount); }

	UFUNCTION(NetMulticast, Reliable)
	void AnnounceRound(int32 Round, uint64 RoundStamp, const FString& RoundLabel);

	UFUNCTION(Client, Reliable)
	void OwnerRound(uint64 RoundStamp);

	UFUNCTION(NetMulticast, Reliable)
	void ObserverRound(uint64 RoundStamp);

	UFUNCTION(NetMulticast, Unreliable)
	void Pulse(uint64 RoundStamp);

	UFUNCTION(NetMulticast, Reliable)
	void Finish();

	void RecordRpc(const TCHAR* Name, uint64 RoundStamp, int32& LastReceived);
	int32 SlotCount = 0;
	int32 SequenceCount = 0;
	int32 StampCount = 0;
	int32 EnabledCount = 0;
	int32 LabelCount = 0;
	int32 PackedStateCount = 0;
	int32 CodeCount = 0;
	int32 OwnerCount = 0;
	int32 ObserverCount = 0;
	// Round one is a snapshot. The server starts RPCs once every client has every actor.
	int32 AnnouncedRound = 1;
	int32 OwnerRpcRound = 1;
	int32 ObserverRpcRound = 1;
	int32 PulseRound = 1;
	bool bConfirmed = false;
};

UCLASS()
class ARmtController : public ATsPlayerControllerBase
{
	GENERATED_BODY()

public:
	virtual void Tick(float DeltaSeconds) override;

private:
	UFUNCTION(Server, Reliable)
	void ReportRound(uint64 WireSession, uint64 ReceivedStamp, uint64 VisibleSum);

	int32 NextRound = 1;
	double NextDiagnostic = 0.0;
};

UCLASS()
class ARmtGameMode : public AGameModeBase
{
	GENERATED_BODY()

public:
	ARmtGameMode();
	virtual void BeginPlay() override;
	virtual void PostLogin(APlayerController* NewPlayer) override;
	virtual void Logout(AController* Exiting) override;
	virtual void Tick(float DeltaSeconds) override;
	void ReceiveReport(ARmtController* Controller, uint64 WireSession, uint64 ReceivedStamp, uint64 VisibleSum);

private:
	void SpawnProbe(APlayerController* ProbeOwner);
	void PublishBatch();

	UPROPERTY()
	TArray<TObjectPtr<APlayerController>> Controllers;

	UPROPERTY()
	TArray<TObjectPtr<ARmtProbe>> Probes;

	UPROPERTY()
	TObjectPtr<APlayerController> WarmupController;

	uint64 WarmupPlayer = 0;
	TMap<uint64, uint64> WireByPlayer;
	TSet<uint64> ReportedThisRound;
	uint64 LastSetupPass = 0;
	int32 NextPublishIndex = INDEX_NONE;
	double NextPublishTime = 0.0;
	bool bPublishingFinish = false;
};
