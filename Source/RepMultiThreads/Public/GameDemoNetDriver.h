// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "TsRep.h"
#include "Engine/DemoNetDriver.h"
#include "GameDemoNetDriver.generated.h"

UCLASS(BlueprintType, Blueprintable)
class REPMULTITHREADS_API UGameDemoNetDriver : public UDemoNetDriver, public IGameNetDriverInterface
{
	GENERATED_BODY()

	virtual bool InitConnect(FNetworkNotify* InNotify, const FURL& ConnectURL, FString& Error) override;

	virtual void BeginDestroy() override;

	virtual void TickDispatch(float DeltaSeconds) override;

	virtual UObject* GetObject(const uint64 InNetGUIDValue) const override;

	virtual void TickFlush(float DeltaSeconds) override;
};
