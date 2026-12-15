// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "TsPlayerControllerBase.h"
#include "GameFramework/PlayerState.h"
#include "TsPlayerStateBase.generated.h"

UCLASS(BlueprintType)
class REPMULTITHREADS_API ATsPlayerStateBase : public APlayerState, public ITsRepExecObject
{
	GENERATED_BODY()
	GENERATED_NS_HEADER()
	ATsPlayerStateBase(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());
protected:
	UPROPERTY()
	FOnTsRPCRepDelegate OnTsRPCRepDelegate;
	UPROPERTY(Replicated)
	int64 ReplayNetGUID = 0;
	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

	virtual void PostActorCreated() override;
};
