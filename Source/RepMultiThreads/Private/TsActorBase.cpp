// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsActorBase.h"

#include "GameDemoNetDriver.h"
#include "Net/UnrealNetwork.h"
#include "RepUtils.h"
#include "GameFramework/GameModeBase.h"

GENERATED_NS_BODY(ATsActorBase);

void ATsActorBase::PostActorCreated()
{
	FTsRepBpUtils::PropertyRegister(this);
	Super::PostActorCreated();
}

void ATsActorBase::PreReplication(IRepChangedPropertyTracker& ChangedPropertyTracker)
{
	Super::PreReplication(ChangedPropertyTracker);
	FTsRep::Instance().SaveRepMovement(this, GetActorLocation());
}
