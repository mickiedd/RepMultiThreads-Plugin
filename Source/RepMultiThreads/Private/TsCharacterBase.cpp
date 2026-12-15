// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsCharacterBase.h"

#include "GameDemoNetDriver.h"
#include "RepUtils.h"
#include "GameFramework/GameModeBase.h"
#include "Net/UnrealNetwork.h"
GENERATED_NS_BODY(ATsCharacterBase)

void ATsCharacterBase::PossessedBy(AController* NewController)
{
	if (!::IsValid(NewController)) return;

	Super::PossessedBy(NewController);
	if (!IsRunningDedicatedServer() || !FTsRep::IsValid()) return;
	if (auto OwnerPlayerUniqueId = FTsRepUtils::GetUniqueNumberFromNetConnection(NewController->GetNetConnection()))
	{
		FTsRep::Thread()[ERepFun_Main]->ServerSavePlayerLocation(OwnerPlayerUniqueId, FTsRepUtils::GetUniqueID(this), GetActorLocation());
		// Save to Relevancy.
		FTsRep::Instance().SavePlayerActorRelevancy(OwnerPlayerUniqueId, this, false);
	}
}

void ATsCharacterBase::PostActorCreated()
{
	FTsRepBpUtils::PropertyRegister(this);
	Super::PostActorCreated();
}

void ATsCharacterBase::PreReplication(IRepChangedPropertyTracker& ChangedPropertyTracker)
{
	Super::PreReplication(ChangedPropertyTracker);
	FTsRep::Instance().SaveRepMovement(this, GetActorLocation());
}
