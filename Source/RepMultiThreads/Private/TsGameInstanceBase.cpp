// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsGameInstanceBase.h"
#include "TsRepThread.h"
#include "Async/Async.h"
#include "TsRep.h"
#include "Engine/PackageMapClient.h"
#include "Engine/LevelScriptActor.h"
#include "Engine/Level.h"
#include "GameFramework/WorldSettings.h"
#include "WorldPartition/DataLayer/WorldDataLayers.h"
#include <RepUtils.h>

DECLARE_CYCLE_STAT(TEXT("TsRep Neibour Queue"), STAT_TsRep_NeibourQueue, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRep Neibour Batch Dispatch"), STAT_TsRep_NeibourBatchDispatch, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Queue Calls"), STAT_TsRep_NeibourQueueCalls, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Queue Objects"), STAT_TsRep_NeibourQueueObjects, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Unique Objects Added"), STAT_TsRep_NeibourUniqueObjectsAdded, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Duplicate Objects Coalesced"), STAT_TsRep_NeibourDuplicateObjectsCoalesced, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Requests Coalesced"), STAT_TsRep_NeibourRequestsCoalesced, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Tasks Scheduled"), STAT_TsRep_NeibourTasksScheduled, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Pending Objects"), STAT_TsRep_NeibourPendingObjects, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Batch Dispatches"), STAT_TsRep_NeibourBatchDispatches, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Objects Dispatched"), STAT_TsRep_NeibourObjectsDispatched, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Invalid Objects Skipped"), STAT_TsRep_NeibourInvalidObjectsSkipped, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Dynamic Delegate Calls"), STAT_TsRep_NeibourDynamicDelegateCalls, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Neibour Native Multicast Calls"), STAT_TsRep_NeibourNativeMulticastCalls, STATGROUP_TsRepThread);

GENERATED_DELEGATE_METHOD(UTsGameInstanceBase)

bool UTsGameInstanceBase::ExecuteRPC(const FNetworkGUID& InObjGUID, const uint16 InMsgId, const TArray<uint8>& InBuffer)
{
	UObject* ToObj = FTsRep::Cache().NetDriver->GetObject(InObjGUID.ObjectId);
	return OnTsRPCObjSpecificRepDelegate.ExecuteIfBound(ToObj, InMsgId, InBuffer);
}

bool UTsGameInstanceBase::ExecuteRawData(const uint16 InFromDSPort, const uint16 InMsgId, const TArray<uint8>& InBuffer)
{
	return OnTsRawDataRepDelegate.ExecuteIfBound(InFromDSPort, InMsgId, InBuffer);
}

void UTsGameInstanceBase::Ack(const FTsRepArchive* TsRepArchive, const uint64 NewPlayer, const uint8 PropertyIndex)
{
	if (!GIsReliableMechanismEnabled || !FTsRep::IsValid()) return;

	if (IsFromOtherWorld()) { return; }
	if (const auto OuterInterface = Cast<ITsRepExecObject>(GetOuter()); OuterInterface && OuterInterface->IsFromOtherWorld()) { return; }
	EServerRawDataType DataType = EServerRawDataType::DataType_Global;
	if (TsRepArchive == FTsRep::Instance().SharedPrivateRepArchive())
	{
		DataType = EServerRawDataType::DataType_PlayerSpecify_Reliable;
	}
	if (!bEverAcked.Contains(DataType) || !bEverAcked[DataType].Contains(PropertyIndex) || !TsRepArchive->HasReceivedSomething(PropertyIndex) || (TsRepArchive->IsValid() && const_cast<FTsRepArchive*>(TsRepArchive)->IsReliable(PropertyIndex, false)))
	{
		FTsRep::Thread()[ERepFun_Main]->ServerAck_RawData(DataType, PropertyIndex);
		// Run In Next frame.
		TWeakObjectPtr<ThisClass> WeakThis(this);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, DataType, PropertyIndex]()
		{
			if (WeakThis.IsValid())
			{
				WeakThis->bEverAcked.FindOrAdd(DataType).Add(PropertyIndex);
			}
		});
	}
}

void UTsGameInstanceBase::OnStart()
{

	if (auto World = GetWorld();
		World && IsRunningDedicatedServer())
	{
		// Handle persistent level and all loaded sub-levels
		const TArray<ULevel*>& Levels = World->GetLevels();
		for (const ULevel* Level : Levels)
		{
			if (!Level) continue;
			if (AWorldSettings* LevelWorldSettings = Level->GetWorldSettings())
			{
				FTsRepUtils::SaveAlwaysRelevancy(FTsRepUtils::GetUniqueID(LevelWorldSettings));
			}
			if (const ALevelScriptActor* LevelScript = Level->GetLevelScriptActor())
			{
				FTsRepUtils::SaveAlwaysRelevancy(FTsRepUtils::GetUniqueID(LevelScript));
			}
		}
		// World-level data layers
		if (World->GetWorldDataLayers())
		{
			FTsRepUtils::SaveAlwaysRelevancy(FTsRepUtils::GetUniqueID(World->GetWorldDataLayers()));
		}
	}

	Super::OnStart();
}

void UTsGameInstanceBase::Shutdown()
{
	bEverAcked.Empty();
	if (auto World = GetWorld();
		World && IsRunningDedicatedServer())
	{
		// Mirror the registrations in OnStart across all loaded levels
		const TArray<ULevel*>& Levels = World->GetLevels();
		for (const ULevel* Level : Levels)
		{
			if (!Level) continue;
			if (const AWorldSettings* LevelWorldSettings = Level->GetWorldSettings())
			{
				FTsRepUtils::RemoveAlwaysRelevancy(FTsRepUtils::GetUniqueID(LevelWorldSettings));
			}
			if (const ALevelScriptActor* LevelScript = Level->GetLevelScriptActor())
			{
				FTsRepUtils::RemoveAlwaysRelevancy(FTsRepUtils::GetUniqueID(LevelScript));
			}
		}
		if (World->GetWorldDataLayers())
		{
			FTsRepUtils::RemoveAlwaysRelevancy(FTsRepUtils::GetUniqueID(World->GetWorldDataLayers()));
		}
	}
	// The owning net driver joins the workers when its socket is torn down.
	Super::Shutdown();
}

void UTsGameInstanceBase::Init()
{
	FTsRepBpUtils::PropertyRegister(this);
	Super::Init();
}

void UTsGameInstanceBase::ReceivedWorldChanged_Implementation(UWorld* OldWorld, UWorld* NewWorld)
{
}

void UTsGameInstanceBase::OnWorldChanged(UWorld* OldWorld, UWorld* NewWorld)
{
	Super::OnWorldChanged(OldWorld, NewWorld);

	ReceivedWorldChanged(OldWorld, NewWorld);

	if (IsRunningDedicatedServer() || !FTsRep::IsValid()) return;

	if (NewWorld == nullptr)
	{
		// Private Archives.
		FTsRep::Thread()[ERepFun_Main]->PushCommonPendingData(C_ClientClearPrivateArchiveCaches, nullptr, 0);
		// Game Thread.
		FTsRep::Instance().SharedPrivateRepArchive()->ClearPropertyMapMemory();
	}
	else // NewWorld != nullptr
	{
		if (FTsRep::Instance().GlobalRepArchive()->IsValid())
		{
			// Because When Leaving a Level, the System will deallocating the TLS memory of the Worker Threads, So we need to find a way to Recover the Global Archive's Caches.
			// Try to Recover to the TsRep Threads's using the Game Threads' Caches.
			FTsRepWriter HelperTsRepWriter;
			TArray<FTsRepPropertySimpleInfo> OutPropertiesSimpleMap;
			FTsRep::Instance().GlobalRepArchive()->GetPropertiesMapCopy(OutPropertiesSimpleMap);
			HelperTsRepWriter << OutPropertiesSimpleMap;
			FTsRep::Thread()[ERepFun_Main]->PushCommonPendingData(C_ClientTryToRecoverGlobalArchiveCaches, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
		}
	}
}

bool UTsGameInstanceBase::Exec(UWorld* InWorld, const TCHAR* Cmd, FOutputDevice& Out)
{
	if (!IsRunningDedicatedServer() && (FParse::Command(&Cmd, TEXT("ClientReturnToMainMenu")) ||
		FParse::Command(&Cmd, TEXT("ClientDisconnectNow"))))
	{
		APlayerController* Controller = InWorld ? InWorld->GetFirstPlayerController() : nullptr;
		if (!Controller || !OnPlayerLogoutDelegate.ExecuteIfBound(Controller, FString(Cmd)))
		{
			ReturnToMainMenu();
		}
		return true;
	}
	if (FParse::Command(&Cmd, TEXT("DebugMessageS2C")))
	{
		check(!IsRunningDedicatedServer())
		// Cmd: DebugMessageS2C uint8,string
		// TODO: Extract to ReceivedDebugMessageS2C
		TArray<FString> OutArr;
		const FString CmdStr = FString(Cmd);
		CmdStr.ParseIntoArray(OutArr, TEXT(","), true);
		if (OutArr.Num() < 2)
		{
			UE_LOG(LogNet, Warning, TEXT("DebugMessageS2C Command Error: %s"), *CmdStr);
			return false;
		}
		uint8 InType = FCString::Atoi(*OutArr[0]);
		FString InMessage = OutArr[1];
		ReceivedDebugMessageS2C(InType, InMessage);
		return true;
	}
	return Super::Exec(InWorld, Cmd, Out);
}

void UTsGameInstanceBase::QueueNeibourHoodChanged(const TArray<UObject*>& InObjs, const int32 InDelayFrames)
{
	check(IsInGameThread());
	SCOPE_CYCLE_COUNTER(STAT_TsRep_NeibourQueue);
	INC_DWORD_STAT(STAT_TsRep_NeibourQueueCalls);
	INC_DWORD_STAT_BY(STAT_TsRep_NeibourQueueObjects, InObjs.Num());

	const bool bTaskRunning = PendingNeibourHoodChangedTaskId != 0
		&& FTsRep::Task().IsTaskRunning(PendingNeibourHoodChangedTaskId);
	if (!bTaskRunning)
	{
		PendingNeibourHoodChangedObjs.Reset();
		PendingNeibourHoodChangedTaskId = 0;
	}
	else
	{
		INC_DWORD_STAT(STAT_TsRep_NeibourRequestsCoalesced);
	}

	for (UObject* Obj : InObjs)
	{
		if (!Obj)
		{
			continue;
		}
		const TWeakObjectPtr<UObject> WeakObj(Obj);
		if (PendingNeibourHoodChangedObjs.Contains(WeakObj))
		{
			INC_DWORD_STAT(STAT_TsRep_NeibourDuplicateObjectsCoalesced);
			continue;
		}
		PendingNeibourHoodChangedObjs.Add(WeakObj);
		INC_DWORD_STAT(STAT_TsRep_NeibourUniqueObjectsAdded);
	}
	SET_DWORD_STAT(STAT_TsRep_NeibourPendingObjects, PendingNeibourHoodChangedObjs.Num());

	if (PendingNeibourHoodChangedTaskId == 0 && PendingNeibourHoodChangedObjs.Num() > 0)
	{
		TWeakObjectPtr<UTsGameInstanceBase> WeakThis(this);
		PendingNeibourHoodChangedTaskId = FTsRep::Task().AddDelayTask([WeakThis]()
		{
			if (UTsGameInstanceBase* GameInstance = WeakThis.Get())
			{
				GameInstance->FlushNeibourHoodChanged();
			}
		}
#if !UE_BUILD_SHIPPING
		, TEXT("BroadcastNeibourHoodChangedBatch")
#endif
		, InDelayFrames)->TaskID;
		INC_DWORD_STAT(STAT_TsRep_NeibourTasksScheduled);
	}
}

void UTsGameInstanceBase::FlushNeibourHoodChanged()
{
	check(IsInGameThread());
	SCOPE_CYCLE_COUNTER(STAT_TsRep_NeibourBatchDispatch);

	TArray<UObject*> Batch;
	TSet<UObject*> BatchSet;
	Batch.Reserve(PendingNeibourHoodChangedObjs.Num());
	BatchSet.Reserve(PendingNeibourHoodChangedObjs.Num());
	for (const TWeakObjectPtr<UObject>& WeakObj : PendingNeibourHoodChangedObjs)
	{
		if (UObject* Obj = WeakObj.Get())
		{
			Batch.Add(Obj);
			BatchSet.Add(Obj);
		}
		else
		{
			INC_DWORD_STAT(STAT_TsRep_NeibourInvalidObjectsSkipped);
		}
	}

	// Reset before callbacks so reentrant notifications create a new coalescing window.
	PendingNeibourHoodChangedObjs.Reset();
	PendingNeibourHoodChangedTaskId = 0;
	SET_DWORD_STAT(STAT_TsRep_NeibourPendingObjects, 0);
	if (Batch.Num() == 0)
	{
		return;
	}

	INC_DWORD_STAT(STAT_TsRep_NeibourBatchDispatches);
	INC_DWORD_STAT_BY(STAT_TsRep_NeibourObjectsDispatched, Batch.Num());
	if (OnObjNeibourHoodChangedDelegate.IsBound())
	{
		OnObjNeibourHoodChangedDelegate.Execute(Batch);
		INC_DWORD_STAT(STAT_TsRep_NeibourDynamicDelegateCalls);
	}
	if (OnObjNeibourHoodChangedMulticastDelegate.IsBound())
	{
		OnObjNeibourHoodChangedMulticastDelegate.Broadcast(BatchSet);
		INC_DWORD_STAT(STAT_TsRep_NeibourNativeMulticastCalls);
	}
}

void UTsGameInstanceBase::BroadcastPawnRepMovement(APawn* InPawn)
{
	if (!InPawn)
	{
		return;
	}
	OnPawnRepMovementMulticastDelegate.Broadcast(InPawn);
}


void UTsGameInstanceBase::ReceivedDebugMessageS2C_Implementation(uint8 InType, const FString& InMessage)
{
}

void UTsGameInstanceBase::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);
}
