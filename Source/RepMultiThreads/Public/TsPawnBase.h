// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Copyright Epic Games, Inc. All Rights Reserved.
#pragma once
#include "CoreMinimal.h"
#include "GameFramework/Pawn.h"
#include "TsPlayerControllerBase.h"
#include "TsPawnBase.generated.h"

UCLASS()
class REPMULTITHREADS_API ATsPawnBase : public APawn, public ITsRepExecObject
{
	GENERATED_BODY()
	GENERATED_NS_HEADER()
	explicit ATsPawnBase(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());
protected:
	UPROPERTY()
	FOnTsRPCRepDelegate OnTsRPCRepDelegate;
	UPROPERTY(Replicated)
	int64 ReplayNetGUID = 0;
	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

	virtual void PostActorCreated() override;

	virtual void PreReplication(IRepChangedPropertyTracker& ChangedPropertyTracker) override;
};
