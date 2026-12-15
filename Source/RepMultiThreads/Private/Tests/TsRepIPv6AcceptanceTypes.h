// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "TsActorBase.h"
#include "TsPlayerControllerBase.h"
#include "TsGameInstanceBase.h"
#include "GameFramework/GameModeBase.h"
#include "TsRepIPv6AcceptanceTypes.generated.h"

// Native fixtures used only when explicitly launched by -TsRepIPv6Acceptance.
// Their observed properties and RPCs use the production secondary replication path.
UCLASS(NotBlueprintable, Transient)
class UTsRepIPv6AcceptanceGameInstance : public UTsGameInstanceBase
{
	GENERATED_BODY()
};

UCLASS(NotBlueprintable, Transient)
class ATsRepIPv6AcceptanceActor : public ATsActorBase
{
	GENERATED_BODY()
public:
	ATsRepIPv6AcceptanceActor(const FObjectInitializer& ObjectInitializer);
	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;
	virtual bool ExecuteDelegate(const FString& Key, void* Value, ETsNetSerializationParamType Type, int32 DataSize) override;
	UFUNCTION(NetMulticast, Reliable) void ProbeReliable(int32 Sequence);
	UFUNCTION(NetMulticast, Unreliable) void ProbeUnreliable(int32 Sequence);
	int32 LastSequence = 0;
	int32 BlobBytes = 0;
	uint32 BlobGeneration = 0;
	uint32 BlobCRC = 0;
	int32 DuplicateReliable = 0;
	int32 FirstReliable = 0;
	TSet<int32> ReliableSequences;
	TSet<int32> UnreliableSequences;
	int32 MissingReliableThrough(int32 Through) const;
private:
	int32 ProducedSequence = 0;
	double NextUpdate = 0;
};

UCLASS(NotBlueprintable, Transient)
class ATsRepIPv6AcceptanceController : public ATsPlayerControllerBase
{
	GENERATED_BODY()
public:
	ATsRepIPv6AcceptanceController(const FObjectInitializer& ObjectInitializer);
	virtual void Tick(float DeltaSeconds) override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	UFUNCTION(Server, Reliable) void ReportProbe(int32 ReportSerial, int32 Sequence, int32 ReliableCount, int32 UnreliableCount,
		int32 DuplicateCount, int32 ReliableFirst, int32 ReliableThrough, int32 ReliableMissing,
		int32 Bytes, uint32 BlobGeneration, uint32 CRC, uint64 WireSession);
	UFUNCTION(Server, Unreliable) void ReportUnreliable(int32 Sequence);
private:
	double NextReport = 0;
	double EstablishedAt = 0;
	double LossStartedAt = 0;
	double LossDisabledAt = 0;
	int32 LossStartSequence = 0;
	uint64 LossWireSession = 0;
	bool bLossActive = false;
	bool bRecoveryReported = false;
	TWeakObjectPtr<ATsRepIPv6AcceptanceActor> LossActor;
	uint64 ReportWireSession = 0;
	int32 FirstReportSerial = 0;
	TSet<int32> ReceivedReportSerials;
	int32 DuplicateReports = 0;
	bool bAckLossArmSeen = false;
	int32 AckLossStartReportSerial = 0;
	bool bAckLossPendingSeen = false;
	bool bAckLossDrainSeen = false;
	bool bForcedRebindQueued = false;
	uint64 AckLossWireSession = 0;
	uint64 AckLossPrimarySessionToken = 0;
	int32 AckLossReportSerial = 0;
};

UCLASS(NotBlueprintable, Transient)
class ATsRepIPv6AcceptanceGameMode : public AGameModeBase
{
	GENERATED_BODY()
public:
	ATsRepIPv6AcceptanceGameMode(const FObjectInitializer& ObjectInitializer);
	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;
};
