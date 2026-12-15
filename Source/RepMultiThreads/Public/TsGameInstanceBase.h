// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "Engine/GameInstance.h"
#include "TsRep.h"
#include "TsRepThread.h"

#include "TsGameInstanceBase.generated.h"

enum class EServerRawDataType : uint8;
class APawn;
class APlayerController;

DECLARE_MULTICAST_DELEGATE_OneParam(FOnObjNeibourHoodChangedMulticastDelegate, const TSet<UObject*>&);
DECLARE_MULTICAST_DELEGATE_OneParam(FOnPawnRepMovementMulticastDelegate, APawn*);

DECLARE_DELEGATE_TwoParams(FPlayerLogoutDelegate, APlayerController*, const FString&);

UCLASS(BlueprintType)
class REPMULTITHREADS_API UTsGameInstanceBase : public UGameInstance, public ITsRepExecObject
{
	GENERATED_BODY()

protected:
	virtual FTsRepArchive* GetTsRepArchive() override { return nullptr; }
	virtual bool ExecuteDelegate(const FString& Key, void* Value, ETsNetSerializationParamType Type, int32 DataSize) override;
	virtual bool ExecuteRPC(const uint16 InMsgId, const TArray<uint8>& InBuffer) override;
	virtual bool ExecuteRPC(const FNetworkGUID& InObjGUID, const uint16 InMsgId, const TArray<uint8>& InBuffer) override;
	virtual bool ExecuteRawData(const uint16 InFromDSPort, const uint16 InMsgId, const TArray<uint8>& InBuffer) override;
	virtual void Ack(const FTsRepArchive* TsRepArchive, const uint64 NewPlayer, uint8 PropertyIndex) override;
	virtual uint64 GetReplayNetGUID() override { return 0; }
	virtual void SetReplayNetGUID(const FNetworkGUID& InNetGUID) override { }
	virtual bool IsFromOtherWorld() override { return false; }
	virtual void MarkFromOtherWorld(bool Value) override { }
	virtual bool IsRegisterFinish() { return false; }
	virtual void MarkRegisterFinish() override { }
	virtual void UnRegister() override { }
	virtual bool IsPropertyFinishRegistered() override { return false; }
	virtual void SetPropertyFinishRegistered() override { }
	virtual void SetDebugStr(const FString& InStr) override {}
	virtual FString GetDebugStr() override { return FString(); }
	virtual void TickCompare() override { }
	virtual bool IsReplicated() const override { return false; }
	virtual bool IsObjNetGUIDRegistered(UObject* InObj) override { return false; };
	virtual void SetObjNetGUIDRegistered(UObject* InObj) override { };
	virtual TArray<FBlueprintVariableRepData>& GetBPReps() { static TArray<FBlueprintVariableRepData> sEmptyRet; return sEmptyRet; }
	virtual void OnStart() override;
	virtual void Shutdown() override;

	virtual void Init() override;

	UFUNCTION(BlueprintNativeEvent)
	void ReceivedWorldChanged(UWorld* OldWorld, UWorld* NewWorld);

	virtual void OnWorldChanged(UWorld* OldWorld, UWorld* NewWorld) override;

	virtual bool Exec(UWorld* InWorld, const TCHAR* Cmd, FOutputDevice& Out = *GLog) override;



	UFUNCTION(BlueprintNativeEvent)
	void ReceivedDebugMessageS2C(uint8 InType, const FString& InMessage);

	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

	FPlayerLogoutDelegate OnPlayerLogoutDelegate;

public:

	void QueueNeibourHoodChanged(const TArray<UObject*>& InObjs, int32 InDelayFrames);
	void BroadcastPawnRepMovement(APawn* InPawn);


private:

	TMap<EServerRawDataType, TSet<uint8>> bEverAcked;
	TSet<TWeakObjectPtr<UObject>> PendingNeibourHoodChangedObjs;
	uint64 PendingNeibourHoodChangedTaskId = 0;

	void FlushNeibourHoodChanged();

	// Optional native raw message hooks
	UPROPERTY()
	FOnTsRPCRepDelegate OnTsRPCRepDelegate;
	UPROPERTY()
	FOnTsRawDataRepDelegate OnTsRawDataRepDelegate;
	UPROPERTY()
	FOnTsRPCObjSpecificRepDelegate OnTsRPCObjSpecificRepDelegate;
	UPROPERTY()
	FOnObjNeibourHoodChangedDelegate OnObjNeibourHoodChangedDelegate;


public:
	FOnObjNeibourHoodChangedMulticastDelegate OnObjNeibourHoodChangedMulticastDelegate;
	FOnPawnRepMovementMulticastDelegate OnPawnRepMovementMulticastDelegate;
};
