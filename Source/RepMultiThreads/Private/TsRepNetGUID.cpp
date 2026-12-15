// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepNetGUID.h"
#include "UObject/Package.h"
#include "Engine/GameViewportClient.h"
#include "Engine/GameInstance.h"
#include "Engine/Engine.h"
#include "Engine/NetDriver.h"
#include "Engine/World.h"
#include "Misc/Paths.h"

#include "TsRep.h"
#include "TsRepRouter.h"

float GMaxNetGUIDNotAckedDeltaSeconds = 5.0f;
FAutoConsoleVariableRef CVarMaxNetGUIDNotAckedDeltaSeconds(
	TEXT("tsrep.MaxNetGUIDNotAckedDeltaSeconds"),
	GMaxNetGUIDNotAckedDeltaSeconds,
	TEXT("Will Keep telling the server that, this client don't know this NetGUID when Time Delta less then this value.")
	);

int32 GNetGUIDAckedTryCountMax = 60;
FAutoConsoleVariableRef CVarNetGUIDAckedTryCountMax(
	TEXT("tsrep.NetGUIDAckedTryCountMax"),
	GNetGUIDAckedTryCountMax,
	TEXT("Maximum NetGUID mapping transmissions per player. Set to 0 or less to disable sending NetGUID mappings.")
	);

FTsRepNetGUIDData::FTsRepNetGUIDData(uint16 InDSPort, FNetworkGUID InOuterNetGUID, FNetworkGUID InNetGUID, const FString& InObjName, FVector InObjLocation, FRotator InObjRotation)
{
	FBitWriter Writer(0, true);
	check (InOuterNetGUID.IsValid())
	check(InDSPort != FTsRepRouter::GetTsRouterThread()->GetSlaveDSPort())
	Writer << InDSPort;
	Writer << InOuterNetGUID;
	Writer << InNetGUID;

	// Transform presence is stated explicitly in a flag byte instead of being inferred from the path
	// string containing '/'. Same bytes on the wire for every case the old code produced, but the
	// reader no longer has to re-derive the layout from payload content - previously any change to
	// the name form would have silently dropped Location/Rotation on spawned actors.
	FString ObjectPathName = InObjName;
	const bool bIsArchetype = ObjectPathName.Contains(TEXT("/"));

	ETsRepNetGUIDPayloadFlags Flags = ETsRepNetGUIDPayloadFlags::None;
	if (bIsArchetype)
	{
		EnumAddFlags(Flags, ETsRepNetGUIDPayloadFlags::IsArchetype);
		EnumAddFlags(Flags, ETsRepNetGUIDPayloadFlags::HasTransform);
	}

	uint8 FlagBits = static_cast<uint8>(Flags);
	Writer << FlagBits;
	// ObjName is functional (class path for the cross-DS spawn, or sub-object / world name) and is
	// always sent.
	Writer << ObjectPathName;
	if (EnumHasAnyFlags(Flags, ETsRepNetGUIDPayloadFlags::HasTransform))
	{
		Writer << InObjLocation;
		Writer << InObjRotation;
	}

	check(Data == nullptr)

	DataSize = Writer.GetNumBytes();
	Data = FMemory::Malloc(DataSize);
	FMemory::Memzero(Data, DataSize);
	FMemory::Memcpy(Data, Writer.GetData(), DataSize);
}

FTsRepNetGUIDData::~FTsRepNetGUIDData()
{
	FMemory::Free(Data);
	DataSize = 0;
}

void* FTsRepNetGUIDData::GetData() const
{
	check(Data)
	return Data;
}

SIZE_T FTsRepNetGUIDData::GetDataSize() const
{
	return DataSize;
}

void FTsRepNetGUID::ServerAcked(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const uint64 InPlayerUniqueId)
{
	check(IsRunningDedicatedServer())
	// Find-only, never create. An ack for a NetGUID mapping we are not currently tracking (never
	// sent, or already cleared when the player disconnected) is meaningless — the entry only exists
	// to drive pending resends. Using FindOrAdd here let a late/stale inbound ack from a
	// just-disconnected player resurrect the PlayerTryCounts/AckedPlayerUniqueIds entry that
	// disconnect-time Clear() removed, leaving a permanent residual in ClientTsRepNetGUID (the
	// "not removed" debug-check error). This mirrors ServerNotAcked, which is already find-only.
	TMap<FNetworkGUID, FTsRepNetGUIDInfo>* NetGUIDInfoMap = NetGUIDObjLookup.Find(InFromDSPort);
	if (!NetGUIDInfoMap)
	{
		return;
	}
	FTsRepNetGUIDInfo* NetGUIDInfo = NetGUIDInfoMap->Find(InNetGUID);
	if (!NetGUIDInfo)
	{
		return;
	}
	NetGUIDInfo->AckedPlayerUniqueIds.Add(InPlayerUniqueId);
	NetGUIDInfo->PlayerTryCounts.FindOrAdd(InPlayerUniqueId) = 0;
}

void FTsRepNetGUID::ServerNotAcked(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const uint64 InPlayerUniqueId)
{
	if (TMap<FNetworkGUID, FTsRepNetGUIDInfo>* NetGUIDInfoMap = NetGUIDObjLookup.Find(InFromDSPort))
	{
		if (FTsRepNetGUIDInfo* NetGUIDInfo = NetGUIDInfoMap->Find(InNetGUID))
		{
			NetGUIDInfo->AckedPlayerUniqueIds.Remove(InPlayerUniqueId);
			NetGUIDInfo->PlayerTryCounts.Remove(InPlayerUniqueId);
			return;
		}
	}
	UE_LOG(LogTsRepThread, Verbose,
		TEXT("[NetGUIDNotAck] no tracked mapping to clear. DSPort[%u] NetGUID[%llu] Player[%llu]."),
		InFromDSPort, InNetGUID.ObjectId, InPlayerUniqueId);
}

void FTsRepNetGUID::ServerNotAcked(const uint16 InFromDSPort)
{
	NetGUIDObjLookup.Remove(InFromDSPort);
}

void FTsRepNetGUID::SaveLocation(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const FVector& InObjLocation)
{
	if (!NetGUIDObjLookup.Contains(InFromDSPort))
	{
		NetGUIDObjLookup.Add(InFromDSPort);
	}
	if (!NetGUIDObjLookup[InFromDSPort].Contains(InNetGUID))
	{
		NetGUIDObjLookup[InFromDSPort].Add(InNetGUID);
	}
	NetGUIDObjLookup[InFromDSPort][InNetGUID].ObjLocation = InObjLocation;
}

FVector FTsRepNetGUID::GetLocation(const uint16 InFromDSPort, const FNetworkGUID InNetGUID) const
{
	if (NetGUIDObjLookup.Contains(InFromDSPort) && NetGUIDObjLookup[InFromDSPort].Contains(InNetGUID))
	{
		return NetGUIDObjLookup[InFromDSPort][InNetGUID].ObjLocation;
	}
	return FVector::Zero();
}

bool FTsRepNetGUID::IsAcked(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const uint64 InPlayerUniqueId) const
{
	if (NetGUIDObjLookup.Contains(InFromDSPort) && NetGUIDObjLookup[InFromDSPort].Contains(InNetGUID))
	{
		return NetGUIDObjLookup[InFromDSPort][InNetGUID].AckedPlayerUniqueIds.Contains(InPlayerUniqueId);
	}
	return false;
}

bool FTsRepNetGUID::IsTryCountLimitReached(const uint16 InFromDSPort, const FNetworkGUID InNetGUID,
	const uint64 InPlayerUniqueId) const
{
	if (GNetGUIDAckedTryCountMax <= 0)
	{
		return true;
	}
	if (const TMap<FNetworkGUID, FTsRepNetGUIDInfo>* NetGUIDInfoMap = NetGUIDObjLookup.Find(InFromDSPort))
	{
		if (const FTsRepNetGUIDInfo* NetGUIDInfo = NetGUIDInfoMap->Find(InNetGUID))
		{
			if (const int32* TryCount = NetGUIDInfo->PlayerTryCounts.Find(InPlayerUniqueId))
			{
				return *TryCount >= GNetGUIDAckedTryCountMax;
			}
		}
	}
	return false;
}

int32 FTsRepNetGUID::IncreaseTryCount(const uint16 InFromDSPort, const FNetworkGUID InNetGUID,
	const uint64 InPlayerUniqueId)
{
	return ++NetGUIDObjLookup.FindOrAdd(InFromDSPort).FindOrAdd(InNetGUID).PlayerTryCounts.FindOrAdd(InPlayerUniqueId);
}

int32 FTsRepNetGUID::GetTryCountMax()
{
	return GNetGUIDAckedTryCountMax;
}

bool FTsRepNetGUID::Read(uint8* InBuffer, const SIZE_T InBufferSize, uint16& OutDSPort, FNetworkGUID& OutOuterNetGUID, FNetworkGUID& OutNetGUID, FVector& OutLocation, FRotator& OutRotation, FString& OutObjectPathName)
{
	check(!IsRunningDedicatedServer())
	FBitReader Reader(InBuffer, InBufferSize * 8);
	Reader << OutDSPort;
	Reader << OutOuterNetGUID;
	Reader << OutNetGUID;

	// Mirrors FTsRepNetGUIDData's writer: the transform's presence comes from the flag byte rather
	// than from re-testing the path string for '/'. Must stay in lockstep with the writer.
	uint8 FlagBits = 0;
	Reader << FlagBits;
	const ETsRepNetGUIDPayloadFlags Flags = static_cast<ETsRepNetGUIDPayloadFlags>(FlagBits);

	Reader << OutObjectPathName;
	if (EnumHasAnyFlags(Flags, ETsRepNetGUIDPayloadFlags::HasTransform))
	{
		Reader << OutLocation;
		Reader << OutRotation;
	}

	// Previously this always returned true, so a truncated or corrupt payload was handed to the
	// spawn path as if it had parsed cleanly.
	if (Reader.IsError())
	{
		UE_LOG(LogTsRepThread, Error,
			TEXT("[NetGUIDData] Malformed payload (Flags[0x%02X], Size[%llu], NetGUID[%llu]). Discarding."),
			FlagBits, static_cast<uint64>(InBufferSize), OutNetGUID.ObjectId);
		return false;
	}
	return true;
}

UObject* FTsRepNetGUID::GetObjectFromNetGUID(const uint16 InDSPort, const FNetworkGUID InNetGUID)
{
	check(IsInGameThread())
	if (NetGUIDObjLookup.Contains(InDSPort) &&
		NetGUIDObjLookup[InDSPort].Contains(InNetGUID))
	{
		if (NetGUIDObjLookup[InDSPort][InNetGUID].Obj.IsValid())
		{
			return NetGUIDObjLookup[InDSPort][InNetGUID].Obj.Get();
		}
		NetGUIDObjLookup[InDSPort].Remove(InNetGUID);
	}
	if (FTsRep::Cache().NetDriver && InDSPort == 0)
	{
		return FTsRep::Cache().NetDriver->GetObject(InNetGUID.ObjectId);
	}
	return nullptr;
}

FNetworkGUID FTsRepNetGUID::GetNetGUIDFromObject(const uint16 InDSPort, const UObject* InObj) const
{
	if (InObj == nullptr)
	{
		return FNetworkGUID();
	}

	if (NetGUIDObjLookup.Contains(InDSPort))
	{
		for (const auto& GuidPair : NetGUIDObjLookup[InDSPort])
		{
			if (GuidPair.Value.Obj.Get() == InObj)
			{
				return GuidPair.Key;
			}
		}
	}

	return FNetworkGUID();
}

bool FTsRepNetGUID::HandleReaderData(const uint16 InDSPort, const FNetworkGUID InOuterNetGUID, const FNetworkGUID InNetGUID, const FVector& InLocation, const FRotator& InRotation, const FString& InObjectPathName)
{
	FString OutObjectPathName = InObjectPathName;
	const FString OutObjectName = FPaths::GetCleanFilename(OutObjectPathName);
	bool bRet = false;
#if UE_EDITOR
	FString DebugStr;
#endif
	if (!(GEngine->GameViewport &&
		GEngine->GameViewport->GetGameInstance() &&
		GEngine->GameViewport->GetGameInstance()->GetWorld()))
	{
		return false;
	}
	UWorld* World = GEngine->GameViewport->GetGameInstance()->GetWorld();
	if (!World)
	{
		return false;
	}
	UObject* OuterObj = GetObjectFromNetGUID(InDSPort, InOuterNetGUID);
	UNetDriver* NetDriver = Cast<UNetDriver>(FTsRep::Cache().NetDriver);
	if (InDSPort > 0 && // Only other world's Actor need to Create here.
		OutObjectPathName.Contains("/"))
	{
		if (GetObjectFromNetGUID(InDSPort, InNetGUID))
		{
			// Avoid Infinity Construct for new Actor.
			return true;
		}
		// This is from an Archetype.
		FString FileName = FPaths::GetBaseFilename(OutObjectPathName);
		OutObjectPathName += TEXT(".");
		OutObjectPathName += FileName;
		OutObjectPathName += TEXT("_C");
		if (UClass* Class = LoadObject<UClass>(OuterObj, *OutObjectPathName))
		{
			FActorSpawnParameters SpawnParameters;
			SpawnParameters.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
			if (AActor* NewActor = World->SpawnActor<AActor>(Class, InLocation, InRotation, SpawnParameters))
			{
#if UE_EDITOR
				NewActor->SetActorLabel(*FString::Printf(TEXT("%s_%llu"), *NewActor->GetName(), InNetGUID.ObjectId));
#endif

				NewActor->SetRole(ROLE_SimulatedProxy);
				if (NewActor->Implements<UTsRepExecObject>())
				{
					Cast<ITsRepExecObject>(NewActor)->MarkFromOtherWorld(true);
				}
				CacheNetGUID(InDSPort, InNetGUID, NewActor);
				bRet = true;
			}
		}
	}
	else if (OuterObj)
	{
#if UE_EDITOR
		DebugStr.Append(FString::Printf(TEXT("OuterObj:%s,%llu;"), *OuterObj->GetName(), InOuterNetGUID.ObjectId));
#endif
		if (UObject* Obj = FindObjectFast<UObject>(OuterObj, *OutObjectName, EFindObjectFlags::None))
		{
			CacheNetGUID(InDSPort, InNetGUID, Obj);
			bRet = true;
		}
	}
	else if (InDSPort == 0 &&
		InOuterNetGUID.IsValid() &&
		InNetGUID.IsValid() &&
		World->IsGameWorld() &&
		!World->bIsTearingDown &&
		NetDriver &&
		NetDriver->GetWorld() == World &&
		UWorld::RemovePIEPrefix(OutObjectName).Equals(UWorld::RemovePIEPrefix(World->GetName()), ESearchCase::CaseSensitive))
	{
		// The package at the root of the local world has no outer mapping to send. Bootstrap it from
		// the active NetDriver's world so dependent level and actor NetGUIDs can resolve normally.
		if (UPackage* WorldPackage = World->GetPackage())
		{
			CacheNetGUID(InDSPort, InOuterNetGUID, WorldPackage);
			CacheNetGUID(InDSPort, InNetGUID, World);
			bRet = true;
		}
	}
#if UE_EDITOR
	if (bRet)
	{
		const auto CachedObj = GetObjectFromNetGUID(InDSPort, InNetGUID);
		UE_LOG(LogTsRepThread, Log, TEXT("%s - FromDS[%d], Object[%s,%s,%s] for NetGUID[%llu], OuterNetGUID[%llu] Cached.%s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			InDSPort,
			*OutObjectPathName,
			*OutObjectName,
			CachedObj ? *CachedObj->GetName() : TEXT("NULL"),
			InNetGUID.ObjectId,
			InOuterNetGUID.ObjectId,
			*DebugStr);
	}
	else
	{
		UE_LOG(LogTsRepThread, Error, TEXT("%s - Object[%s,%s] for NetGUID[%llu], OuterNetGUID[%llu] not Found.%s"),
		ANSI_TO_TCHAR(__FUNCTION__),
		*OutObjectPathName,
		*OutObjectName,
		InNetGUID.ObjectId,
		InOuterNetGUID.ObjectId,
		*DebugStr);
	}
#endif
	return bRet;
};

void FTsRepNetGUID::CacheNetGUID(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, UObject* InObj)
{
	// Clear any existing cache entries that point to the same object to avoid duplicate mappings
	if (InObj != nullptr)
	{
		// The local driver refreshes this mapping for every property update.
		// Only a change of identity can introduce a new duplicate.
		if (const auto* Port = NetGUIDObjLookup.Find(InFromDSPort))
		{
			const auto* Cached = Port->Find(InNetGUID);
			if (Cached && Cached->Obj.Get() == InObj) return;
		}
		for (auto& PortItr : NetGUIDObjLookup)
		{
			for (auto GuidItr = PortItr.Value.CreateIterator(); GuidItr; ++GuidItr)
			{
				if (GuidItr.Value().Obj.Get() == InObj)
				{
					// Skip if this is the exact mapping we're about to set
					if (PortItr.Key == InFromDSPort && GuidItr.Key() == InNetGUID)
					{
						continue;
					}
					UE_LOG(LogTsRepThread, Warning, TEXT("%s - Removing duplicate mapping for object %s from FromDSPort %d, NetGUID %llu"),
						ANSI_TO_TCHAR(__FUNCTION__),
						*InObj->GetName(),
						PortItr.Key,
						GuidItr.Key().ObjectId);
					GuidItr.RemoveCurrent();
				}
			}
		}
	}

	NetGUIDObjLookup.FindOrAdd(InFromDSPort).FindOrAdd(InNetGUID).Obj = InObj;
}

void FTsRepNetGUID::Clear(const uint64 InPlayerUniqueId)
{
	for (auto& Itr : NetGUIDObjLookup)
	{
		for (auto& SubItr : Itr.Value)
		{
			const bool bRemovedAck = SubItr.Value.AckedPlayerUniqueIds.Remove(InPlayerUniqueId) > 0;
			const bool bRemovedTryCount = SubItr.Value.PlayerTryCounts.Remove(InPlayerUniqueId) > 0;
			if (bRemovedAck || bRemovedTryCount)
			{
				UE_LOG(LogTsRepThread, Log, TEXT("%s - [%llu] Removed from NetGUIDAckedLookup[%llu]."),
					ANSI_TO_TCHAR(__FUNCTION__),
					InPlayerUniqueId,
					SubItr.Key.ObjectId);
			}
		}
	}
}

bool FTsRepNetGUID::ContainsPlayer(const uint64 InPlayerUniqueId) const
{
	for (const auto& DsPortItr : NetGUIDObjLookup)
	{
		for (const auto& NetGUIDItr : DsPortItr.Value)
		{
			if (NetGUIDItr.Value.AckedPlayerUniqueIds.Contains(InPlayerUniqueId) ||
				NetGUIDItr.Value.PlayerTryCounts.Contains(InPlayerUniqueId))
			{
				return true;
			}
		}
	}
	return false;
}

void FTsRepNetGUID::Clear()
{
	NetGUIDObjLookup.Empty();
	NotAckedNetGUIDLookup.Empty();
}

void FTsRepNetGUID::RemoveAll(const uint16 InFromDSPort)
{
	if (InFromDSPort > 0)
	{
		// Remove Objects that From other worlds.
		AsyncTask(ENamedThreads::GameThread, [InFromDSPort]()
		{
			auto NetGUIDMap = FTsRep::Instance().ClientTsRepNetGUID()->GetNetGUIDInfo(InFromDSPort);
			for (auto& Item : NetGUIDMap)
			{
				if (AActor* Actor = Cast<AActor>(FTsRep::Instance().ClientTsRepNetGUID()->GetObjectFromNetGUID(InFromDSPort, Item.Key)))
				{
					Actor->Destroy(true);
				}
				FTsRep::Instance().ClientTsRepNetGUID()->InnerRemove(InFromDSPort, Item.Key);
			}
			FTsRep::Instance().ClientTsRepNetGUID()->RemoveNetGUIDInfo(InFromDSPort);
		});
	}
	NotAckedNetGUIDLookup.Remove(InFromDSPort);
}

void FTsRepNetGUID::RemoveAllForSession(
	const uint16 InFromDSPort,
	const uint32 ExpectedSessionGeneration,
	const uint64 ExpectedWireSessionId,
	const bool bReplay)
{
	if (InFromDSPort <= 0)
	{
		return;
	}
	AsyncTask(ENamedThreads::GameThread,
		[InFromDSPort, ExpectedSessionGeneration, ExpectedWireSessionId, bReplay]()
		{
			if (!FTsRep::IsValid())
			{
				return;
			}
			FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
			if (!MainRunnable || !MainRunnable->IsDeferredClientPayloadSessionCurrent(
					bReplay, ExpectedSessionGeneration, ExpectedWireSessionId))
			{
				return;
			}
			auto NetGUIDMap = FTsRep::Instance().ClientTsRepNetGUID()->GetNetGUIDInfo(InFromDSPort);
			for (auto& Item : NetGUIDMap)
			{
				if (AActor* Actor = Cast<AActor>(
					FTsRep::Instance().ClientTsRepNetGUID()->GetObjectFromNetGUID(InFromDSPort, Item.Key)))
				{
					Actor->Destroy(true);
				}
				FTsRep::Instance().ClientTsRepNetGUID()->InnerRemove(InFromDSPort, Item.Key);
			}
			FTsRep::Instance().ClientTsRepNetGUID()->RemoveNetGUIDInfo(InFromDSPort);
		});
	NotAckedNetGUIDLookup.Remove(InFromDSPort);
}

void FTsRepNetGUID::Remove(const FNetworkGUID InNetGUID)
{
	for (auto& Itr : NetGUIDObjLookup)
	{
		Itr.Value.Remove(InNetGUID);
	}
}

void FTsRepNetGUID::RemoveByObject(const UObject* InObj)
{
	if (InObj == nullptr)
	{
		return;
	}

	for (auto& PortItr : NetGUIDObjLookup)
	{
		for (auto GuidItr = PortItr.Value.CreateIterator(); GuidItr; ++GuidItr)
		{
			if (GuidItr.Value().Obj.Get() == InObj)
			{
				GuidItr.RemoveCurrent();
			}
		}
	}
}

void FTsRepNetGUID::InnerRemove(const uint16 InFromDSPort, const FNetworkGUID InNetGUID)
{
	if (NetGUIDObjLookup.Contains(InFromDSPort))
	{
		NetGUIDObjLookup[InFromDSPort].Remove(InNetGUID);
	}
}

void FTsRepNetGUID::Remove(const uint16 InFromDSPort, const FNetworkGUID InNetGUID) const
{
	if (InFromDSPort > 0)
	{
		// Remove Objects that From other worlds.
		AsyncTask(ENamedThreads::GameThread, [InFromDSPort, InNetGUID]()
		{
			if (AActor* Actor = Cast<AActor>(FTsRep::Instance().ClientTsRepNetGUID()->GetObjectFromNetGUID(InFromDSPort, InNetGUID)))
			{
				Actor->Destroy(true);
			}
			FTsRep::Instance().ClientTsRepNetGUID()->InnerRemove(InFromDSPort, InNetGUID);
		});
	}
}

void FTsRepNetGUID::RemoveForSession(
	const uint16 InFromDSPort,
	const FNetworkGUID InNetGUID,
	const uint32 ExpectedSessionGeneration,
	const uint64 ExpectedWireSessionId,
	const bool bReplay) const
{
	if (InFromDSPort <= 0)
	{
		return;
	}
	const TWeakObjectPtr<UObject> ExpectedObject =
		FTsRep::Instance().ClientTsRepNetGUID()->GetObjectFromNetGUID(InFromDSPort, InNetGUID);
	AsyncTask(ENamedThreads::GameThread,
		[InFromDSPort, InNetGUID, ExpectedSessionGeneration, ExpectedWireSessionId,
			bReplay, ExpectedObject]()
		{
			if (!FTsRep::IsValid())
			{
				return;
			}
			FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
			if (!MainRunnable || !MainRunnable->IsDeferredClientPayloadSessionCurrent(
					bReplay, ExpectedSessionGeneration, ExpectedWireSessionId))
			{
				return;
			}
			UObject* CurrentObject =
				FTsRep::Instance().ClientTsRepNetGUID()->GetObjectFromNetGUID(InFromDSPort, InNetGUID);
			if (CurrentObject != ExpectedObject.Get())
			{
				return;
			}
			if (AActor* Actor = Cast<AActor>(CurrentObject))
			{
				Actor->Destroy(true);
			}
			FTsRep::Instance().ClientTsRepNetGUID()->InnerRemove(InFromDSPort, InNetGUID);
		});
}

bool FTsRepNetGUID::Check(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const UObject* InObj)
{
	if (NetGUIDObjLookup.Contains(InFromDSPort) &&
		NetGUIDObjLookup[InFromDSPort].Contains(InNetGUID) &&
		NetGUIDObjLookup[InFromDSPort][InNetGUID].Obj.IsValid())
	{
		if (NetGUIDObjLookup[InFromDSPort][InNetGUID].Obj != InObj)
		{
			UE_LOG(LogTsRepThread, Warning, TEXT("Mismatch for %llu [%s,%s]"), InNetGUID.ObjectId, *NetGUIDObjLookup[InFromDSPort][InNetGUID].Obj->GetName(), *InObj->GetName());
		}
		return NetGUIDObjLookup[InFromDSPort][InNetGUID].Obj == InObj;
	}
	return false;
}

FString FTsRepNetGUID::ToString() const
{
	FString RetStr = FString::Printf(TEXT("\n%s\n[NetGUIDObjLookup]"), ANSI_TO_TCHAR(__FUNCTION__));
	for (auto& Item : NetGUIDObjLookup)
	{
		for (auto& SubItem : Item.Value)
		{
			if (SubItem.Value.Obj.IsValid())
			{
				RetStr.Append(FString::Printf(TEXT("\nFromDSPort:%d, NetGUID:%llu, Obj:%s,%s."),
					Item.Key,
					SubItem.Key.ObjectId,
					*SubItem.Value.Obj->GetName(),
					SubItem.Value.Obj->GetOuter() ? *SubItem.Value.Obj->GetOuter()->GetName() : TEXT("")));
			}
			else
			{
				RetStr.Append(FString::Printf(TEXT("\n - FromDSPort:%d, NetGUID:%llu, Invalid Object."),
					Item.Key,
					SubItem.Key.ObjectId));
			}
			RetStr.Append(FString::Printf(TEXT("\nFromDSPort[%d] NetGUID[%llu] Acked Players: "), Item.Key, SubItem.Key.ObjectId));
			for (const auto PlayerUniqueId : SubItem.Value.AckedPlayerUniqueIds)
			{
				RetStr.Append(FString::Printf(TEXT("%llu(TryCount:%d), "), PlayerUniqueId,
					SubItem.Value.PlayerTryCounts.Contains(PlayerUniqueId) ? SubItem.Value.PlayerTryCounts[PlayerUniqueId] : 0));
			}
		}
	}
	RetStr.Append(TEXT("\n"));
	return RetStr;
}

TMap<FNetworkGUID, FTsRepNetGUIDInfo>& FTsRepNetGUID::GetNetGUIDInfo(const uint16 InDSPort)
{
	if (NetGUIDObjLookup.Contains(InDSPort))
	{
		return NetGUIDObjLookup[InDSPort];
	}
	static TMap<FNetworkGUID, FTsRepNetGUIDInfo> EmptyMap;
	return EmptyMap;
}

void FTsRepNetGUID::RemoveNetGUIDInfo(const uint16 InDSPort)
{
	NetGUIDObjLookup.Remove(InDSPort);
}

uint64 FTsRepNetGUID::ToUniversalNetGUID(const uint16 InDSPort, const FNetworkGUID& InNetGUID)
{
	return EnsureMsgf(InNetGUID.ObjectId << 16 >> 16 == InNetGUID.ObjectId, TEXT("%u, %s"), InDSPort, *InNetGUID.ToString()) ?
		static_cast<uint64>(InDSPort) << 48 | InNetGUID.ObjectId : 0;
}

void FTsRepNetGUID::ClientNotAcked(const uint16 InDSPort, const FNetworkGUID& InNetGUID)
{
	check(!IsRunningDedicatedServer())
	const UNIVERSAL_NETGUID InUniversalNetGUID = ToUniversalNetGUID(InDSPort, InNetGUID);
	NotAckedNetGUIDLookup.FindOrAdd(InUniversalNetGUID) = FPlatformTime::Seconds();
}

bool FTsRepNetGUID::IsNetGUIDRecentlyNotAcked(const uint16 InDSPort, const FNetworkGUID& InNetGUID, const double MinDeltaSeconds) const
{
	check(!IsRunningDedicatedServer())
	if (const UNIVERSAL_NETGUID InUniversalNetGUID = ToUniversalNetGUID(InDSPort, InNetGUID);
		NotAckedNetGUIDLookup.Contains(InUniversalNetGUID))
	{
		const double EffectiveMinDeltaSeconds = MinDeltaSeconds >= 0.0
			? MinDeltaSeconds
			: static_cast<double>(GMaxNetGUIDNotAckedDeltaSeconds);
		return FPlatformTime::Seconds() - NotAckedNetGUIDLookup[InUniversalNetGUID] > EffectiveMinDeltaSeconds;
	}
	return true;
}
