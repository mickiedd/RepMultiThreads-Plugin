// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "TsPlayerControllerBase.h"
#include "GameFramework/Character.h"
#include "TsCharacterBase.generated.h"

UCLASS(BlueprintType)
class REPMULTITHREADS_API ATsCharacterBase : public ACharacter, public ITsRepExecObject
{
	GENERATED_BODY()
	GENERATED_NS_HEADER()
	ATsCharacterBase(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());
	virtual void PossessedBy(AController* NewController) override;
protected:
	UPROPERTY()
	FOnTsRPCRepDelegate OnTsRPCRepDelegate;
	UPROPERTY(Replicated)
	int64 ReplayNetGUID = 0;
	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;
	virtual void PostActorCreated() override;
	virtual void PreReplication(IRepChangedPropertyTracker& ChangedPropertyTracker) override;
};
