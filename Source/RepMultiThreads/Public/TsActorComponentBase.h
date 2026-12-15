// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "TsPlayerControllerBase.h"
#include "TsActorComponentBase.generated.h"

UCLASS(BlueprintType, Blueprintable)
class REPMULTITHREADS_API UTsActorComponentBase : public  UActorComponent, public ITsRepExecObject
{
	GENERATED_BODY()
	GENERATED_NS_HEADER()
	UTsActorComponentBase(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());
protected:
	UPROPERTY()
	FOnTsRPCRepDelegate OnTsRPCRepDelegate;
	UPROPERTY(Replicated)
	int64 ReplayNetGUID = 0;
	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

	virtual void OnComponentCreated() override;
};
