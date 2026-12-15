// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsGameStateBase.h"

#include "GameDemoNetDriver.h"
#include "Net/UnrealNetwork.h"
#include "RepUtils.h"
GENERATED_NS_BODY(ATsGameStateBase)

void ATsGameStateBase::PostActorCreated()
{
	FTsRepBpUtils::PropertyRegister(this);
	Super::PostActorCreated();
}

void ATsGameStateBase::UpdateServerTimeSeconds()
{
	Super::UpdateServerTimeSeconds();
	PUSH_ASYNC_PROPERTY(this, ReplicatedWorldTimeSecondsDouble);
}
