// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "TsPlayerControllerBase.h"
#include "GameFramework/GameStateBase.h"
#include "TsGameStateBase.generated.h"

DECLARE_DYNAMIC_DELEGATE_OneParam(FOnReplayStartRecordingDelegate, const FString&, ReplayInfo);
DECLARE_DYNAMIC_DELEGATE(FOnReplayStopRecordingDelegate);

UCLASS(BlueprintType)
class REPMULTITHREADS_API ATsGameStateBase : public AGameStateBase, public ITsRepExecObject
{
	GENERATED_BODY()
	GENERATED_NS_HEADER()
	explicit ATsGameStateBase(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());
	UPROPERTY()
	FOnReplayStartRecordingDelegate OnReplayStartRecordingDelegate;

	UPROPERTY()
	FOnReplayStopRecordingDelegate OnReplayStopRecordingDelegate;

protected:
	UPROPERTY()
	FOnTsRPCRepDelegate OnTsRPCRepDelegate;

	UPROPERTY(Replicated)
	int64 ReplayNetGUID = 0;
	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

	virtual void PostActorCreated() override;

	virtual void UpdateServerTimeSeconds() override;
};
