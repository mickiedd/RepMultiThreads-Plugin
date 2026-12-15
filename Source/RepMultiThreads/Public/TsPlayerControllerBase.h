// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "GameNetDriver.h"
#include "GameFramework/PlayerController.h"
#include "TsRep.h"
#include "TsRepThread.h"
#include "TsPlayerControllerBase.generated.h"

UCLASS(BlueprintType)
class REPMULTITHREADS_API ATsPlayerControllerBase : public APlayerController, public ITsRepExecObject
{
	GENERATED_BODY()
	GENERATED_NS_HEADER()
	ATsPlayerControllerBase(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());
protected:
	UPROPERTY()
	FOnTsRPCRepDelegate OnTsRPCRepDelegate;
	UPROPERTY(Replicated)
	int64 ReplayNetGUID = 0;
	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

	virtual void PostActorCreated() override;

	virtual void Tick(float DeltaSeconds) override
	{
		Super::Tick(DeltaSeconds);
		if (IsRunningDedicatedServer())
		{
			static uint64 LocalCachedFrameCounter = 0;
			if (LocalCachedFrameCounter != GFrameCounter)
			{
				FTsRep::Cache().GFrameCounter = GFrameCounter;
				LocalCachedFrameCounter = GFrameCounter;
			}
		}
	}

	virtual void PreClientTravel(const FString& PendingURL, ETravelType TravelType, bool bIsSeamlessTravel);

	virtual void SetPawn(APawn* InPawn) override;

	virtual void PreReplication(IRepChangedPropertyTracker& ChangedPropertyTracker) override;

	virtual void DestroySpectatorPawn() override;

// Enable network performance analysis. Server Rep Stats is always enabled; the client
// receiver (Client RX) is enabled only when ClientPort > 0.
//   ServerPort  Server WebSocket listen port; 0 keeps tsrep.WsDebug.Port (default 9876).
//   ClientPort  Client receiver WebSocket listen port; 0 (default) enables server only and
//                does not toggle tsrep.ClientBandwidthProfile.Enable. A value >0 enables both.
//   StreamMask  Bitmask of server frames to broadcast; default 0xFF means all. A frame is sent only when its bit is set:
	//                bit0 Stats / bit1 PlayerPings / bit2 BandwidthRecords。
//                Client receiver frames (ClientBandwidthRecords) are controlled separately by
//                the client process's tsrep.WsDebug.SendClientBandwidthRecords and are not in this mask (the DS has no stream).
	UFUNCTION(exec)
	void EnableNetProfile(int32 ServerPort = 0, int32 ClientPort = 0, int32 StreamMask = 0xFF);

	UFUNCTION(exec)
	void DisableNetProfile();
};
