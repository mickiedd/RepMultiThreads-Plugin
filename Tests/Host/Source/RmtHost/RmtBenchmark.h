// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Engine/GameEngine.h"
#include "GameFramework/GameModeBase.h"
#include "GameFramework/PlayerController.h"
#include "TsActorBase.h"
#include "RmtBenchmark.generated.h"

// UE clamps the dedicated server's NetServerMaxTickRate to at least 1 FPS.
// Allow an explicit uncapped run without changing the engine installation.
UCLASS()
class URmtBenchEngine : public UGameEngine
{
	GENERATED_BODY()
public:
	virtual float GetMaxTickRate(float DeltaTime, bool bAllowFrameRateSmoothing = true) const override;
};

// The same logical actor is sent via either one native actor channel or an RMT archive.
// Status, score, energy, and stamp all change every update. Only stamp samples latency.
UCLASS()
class ARmtNativeLoad : public AActor
{
	GENERATED_BODY()
public:
	ARmtNativeLoad();
	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& Out) const override;

	UPROPERTY(Replicated)
	int32 Status = 0;
	UPROPERTY(Replicated)
	int32 Score = 0;
	UPROPERTY(Replicated)
	int32 Energy = 0;
	UPROPERTY(ReplicatedUsing=OnRep_Stamp)
	uint64 Stamp = 0;
	UFUNCTION()
	void OnRep_Stamp();
	UFUNCTION(NetMulticast, Reliable)
	void Publish(uint64 Value, int32 Payload);
	UFUNCTION(Server, Reliable)
	void Echo(uint64 Value, int32 Payload);
};

UCLASS()
class ARmtWorkerLoad : public ATsActorBase
{
	GENERATED_BODY()
public:
	ARmtWorkerLoad(const FObjectInitializer& Initializer);
	virtual void PostActorCreated() override;

	UPROPERTY()
	int32 Status = 0;
	UPROPERTY()
	int32 Score = 0;
	UPROPERTY()
	int32 Energy = 0;
	UPROPERTY()
	uint64 Stamp = 0;
	UFUNCTION()
	void OnRep_Stamp();
	UFUNCTION(NetMulticast, Reliable)
	void Publish(uint64 Value, int32 Payload);
	UFUNCTION(Server, Reliable)
	void Echo(uint64 Value, int32 Payload);
};

// Use stock control messages outside the measured windows for both drivers.
UCLASS()
class ARmtBenchController : public APlayerController
{
	GENERATED_BODY()
public:
	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;
	UFUNCTION(Client, Reliable)
	void Prepare(int32 Phase, int32 Actors);
	UFUNCTION(Client, Reliable)
	void Drain(int32 Phase, double BeginSeconds, double EndSeconds);
	UFUNCTION(Server, Reliable)
	void Ready(int32 Phase, int32 Index);
	UFUNCTION(Server, Reliable)
	void Completed(int32 Phase);
	int32 ClientIndex = 0;
	bool bReady = false;
	bool bCompleted = false;

private:
	void RecordClientFrame(UWorld* Current, ELevelTick TickType, float DeltaSeconds);
	TArray<double> FrameEnds;
};

UCLASS()
class ARmtBenchGameMode : public AGameModeBase
{
	GENERATED_BODY()
public:
	ARmtBenchGameMode();
	virtual void BeginPlay() override;
	virtual void PostLogin(APlayerController* NewPlayer) override;
	virtual void Logout(AController* Exiting) override;
	virtual void Tick(float DeltaSeconds) override;
};
