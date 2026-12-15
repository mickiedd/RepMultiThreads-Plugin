#pragma once

#include "CoreMinimal.h"
#include "GameFramework/GameModeBase.h"
#include "TsActorBase.h"
#include "TsPlayerControllerBase.h"
#include "RmtGameMode.generated.h"

UCLASS()
class ARmtProbe : public ATsActorBase
{
	GENERATED_BODY()

public:
	ARmtProbe(const FObjectInitializer& ObjectInitializer);
	virtual void PostActorCreated() override;
	void Advance();
	void Confirm();
	bool Received(int32 Round, bool bOwner) const;
	bool CheckNotifications(int32 Round, bool bOwner) const;
	bool IsConfirmed() const { return bConfirmed; }

	// Intentionally no Replicated specifiers or DOREPLIFETIME. Only the plugin
	// can deliver these values and invoke their notification functions.
	UPROPERTY()
	int32 Sequence = 0;

	UPROPERTY()
	uint64 Stamp = 0;

	UPROPERTY()
	bool bEnabled = false;

	UPROPERTY()
	FString Label;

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
	void OnRep_Sequence() { Notify(SequenceCount); }

	UFUNCTION()
	void OnRep_Stamp() { Notify(StampCount); }

	UFUNCTION()
	void OnRep_bEnabled() { Notify(EnabledCount); }

	UFUNCTION()
	void OnRep_Label() { Notify(LabelCount); }

	UFUNCTION()
	void OnRep_Code() { Notify(CodeCount); }

	UFUNCTION()
	void OnRep_OwnerValue() { Notify(OwnerCount); }

	UFUNCTION()
	void OnRep_ObserverValue() { Notify(ObserverCount); }

	UFUNCTION(NetMulticast, Reliable)
	void AnnounceRound(int32 Round, uint64 RoundStamp, const FString& RoundLabel);

	UFUNCTION(NetMulticast, Reliable)
	void Finish();

	int32 SequenceCount = 0;
	int32 StampCount = 0;
	int32 EnabledCount = 0;
	int32 LabelCount = 0;
	int32 CodeCount = 0;
	int32 OwnerCount = 0;
	int32 ObserverCount = 0;
	int32 AnnouncedRound = 1;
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
	void ReportRound(uint64 WireSession, uint64 ReceivedStamp, uint64 VisibleValue);

	int32 NextRound = 1;
};

UCLASS()
class ARmtGameMode : public AGameModeBase
{
	GENERATED_BODY()

public:
	ARmtGameMode();
	virtual void BeginPlay() override;
	virtual void PostLogin(APlayerController* NewPlayer) override;
	virtual void Tick(float DeltaSeconds) override;
	void ReceiveReport(ARmtController* Controller, uint64 WireSession, uint64 ReceivedStamp, uint64 VisibleValue);

private:
	UPROPERTY()
	TObjectPtr<ARmtProbe> Probe;

	TMap<uint64, uint64> WireByPlayer;
	TSet<uint64> ReportedThisRound;
};
