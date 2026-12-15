// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsActorComponentBase.h"

#include "GameDemoNetDriver.h"
#include "Net/UnrealNetwork.h"
#include "RepUtils.h"
#include "GameFramework/GameModeBase.h"
GENERATED_NS_BODY(UTsActorComponentBase)

void UTsActorComponentBase::OnComponentCreated()
{
	FTsRepBpUtils::PropertyRegister(this);
	Super::OnComponentCreated();
}
