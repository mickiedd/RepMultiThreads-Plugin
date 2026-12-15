// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsPlayerStateBase.h"

#include "GameDemoNetDriver.h"
#include "Net/UnrealNetwork.h"
#include "RepUtils.h"
#include "TsRep.h"
#include "GameFramework/GameModeBase.h"
GENERATED_NS_BODY(ATsPlayerStateBase)

void ATsPlayerStateBase::PostActorCreated()
{
	FTsRepBpUtils::PropertyRegister(this);
	Super::PostActorCreated();
}
