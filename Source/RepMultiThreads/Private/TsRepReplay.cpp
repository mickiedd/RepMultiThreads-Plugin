// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepReplay.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "HAL/FileManager.h"
#include "UObject/Package.h"

#include "RepUtils.h"
#include "TsRep.h"
#include "TsRepWireCompat.h"
#include "Engine/NetDriver.h"
#include "Engine/PackageMapClient.h"

DEFINE_LOG_CATEGORY(LogTsRepReplay);

FTsRepReplayReader::~FTsRepReplayReader()
{
	if (ReplayObject)
	{
		ReplayObject->MarkAsGarbage();
	}
	ReplayObject = nullptr;
}

TArray<uint8> FTsRepReplayReader::LoadBinFile(const FString& BinExt)
{
	TArray<uint8> NetTypeCacheBuffer;
	IFileManager& FileManager = IFileManager::Get();
	TArray<FString> Files;
	FileManager.FindFiles(Files, *(FPaths::ProjectSavedDir() / TEXT("Profiling") / TEXT("Rep")), *BinExt);
	Files.Sort([](const FString& A, const FString& B)
	{
		const FFileStatData StatDataA = IFileManager::Get().GetStatData(*(FPaths::ProjectSavedDir() / TEXT("Profiling") / TEXT("Rep") / A));
		const FFileStatData StatDataB = IFileManager::Get().GetStatData(*(FPaths::ProjectSavedDir() / TEXT("Profiling") / TEXT("Rep") / B));
		return StatDataA.CreationTime > StatDataB.CreationTime;
	});
	if (Files.Num() > 0)
	{
		if (const FString TsRepBinFileName = FPaths::ProjectSavedDir() / TEXT("Profiling") / TEXT("Rep") / Files[0];
			!FFileHelper::LoadFileToArray(NetTypeCacheBuffer, *TsRepBinFileName))
		{
			UE_LOG(LogTsRepReplay, Error, TEXT("%s load failed."), *TsRepBinFileName)
		}
		else
		{
			UE_LOG(LogTsRepReplay, Log, TEXT("[%s]%s loaded."), *BinExt, *TsRepBinFileName)
		}
	}
	else
	{
		UE_LOG(LogTsRepReplay, Error, TEXT("No %s File Exists."), *BinExt)
	}
	return NetTypeCacheBuffer;
}

void FTsRepReplayReader::LoadRecentNetTypeCache()
{
	if (TArray<uint8> NetTypeCacheBuffer = LoadBinFile(TEXT("tsrepbin"));
		NetTypeCacheBuffer.Num() > 0)
	{
		FTsRepReader Reader(NetTypeCacheBuffer.GetData(), NetTypeCacheBuffer.Num());
		int32 Count = 0;
		while (Reader.GetSizeLeft() > 0)
		{
			NetTypeDataList.Add(Count ++).Read(Reader);
		}
		for (int32 i = 0; i < NetTypeDataList.Num(); ++i)
		{
			switch (auto& NetTypeData = NetTypeDataList[i]; NetTypeData.RawDataType)
			{
			case EServerRawDataType::DataType_ObjSpecify:
			case EServerRawDataType::DataType_ObjSpecify_Reliable:
			case EServerRawDataType::DataType_ObjSpecify1B:
			case EServerRawDataType::DataType_ObjSpecify1B_Reliable:
			case EServerRawDataType::DataType_ObjSpecify2B:
			case EServerRawDataType::DataType_ObjSpecify2B_Reliable:
				{
					ObjTsRepArchiveList.FindOrAdd(NetTypeData.UniqueID).AddNetType(NetTypeData.Key, NetTypeData.Type, NetTypeData.ReliableType, NetTypeData.bUniversal);
					break;
				}
			default: ;
			}
		}
	}
}

void FTsRepReplayReader::LoadRecentNetGUIDLookupMapCache()
{
	if (TArray<uint8> NetGUIDLookupMapBuffer = LoadBinFile(TEXT("netguidbin"));
		NetGUIDLookupMapBuffer.Num() > 0)
	{
		FTsRepReader Reader(NetGUIDLookupMapBuffer.GetData(), NetGUIDLookupMapBuffer.Num());
		while (Reader.GetSizeLeft() > 0)
		{
			OBJECT_UNIQUE_TYPE ObjUniqueId;
			Reader << ObjUniqueId;
			ObjectGUIDLookupMap.FindOrAdd(ObjUniqueId).Read(Reader);
		}
	}
}

void FTsRepReplayReader::LoadRecentDemoReplay()
{
	if (!ReplayObject)
	{
		const FDateTime Now = FDateTime::Now();
		ReplayObject = NewObject<UTsReplayObject>(GetTransientPackage(), *FString::Printf(TEXT("ReplayObject_%s"), *Now.ToString(TEXT("%Y%m%d_%H%M%s"))));
	}
	IFileManager& FileManager = IFileManager::Get();
	TArray<FString> Files;
	FileManager.FindFiles(Files, *(FPaths::ProjectSavedDir() / TEXT("Demos")), *FString("tsrepreplay"));
	Files.Sort([](const FString& A, const FString& B)
	{
		const FFileStatData StatDataA = IFileManager::Get().GetStatData(*(FPaths::ProjectSavedDir() / TEXT("Demos") / A));
		const FFileStatData StatDataB = IFileManager::Get().GetStatData(*(FPaths::ProjectSavedDir() / TEXT("Demos") / B));
		return StatDataA.CreationTime > StatDataB.CreationTime && StatDataA.FileSize > 1024; // File that less than 1K is not finish recording.
	});
	if (Files.Num() > 0)
	{
		auto ApplyPropertyPayload = [&](FTsRepArchive& Archive, const void* Data,
			const SIZE_T DataSize, const TCHAR* ScopeName)
		{
			TsRepWireCompat::FSchemaEnvelopeView SchemaView;
			const TsRepWireCompat::ESchemaEnvelopeResult SchemaResult =
				TsRepWireCompat::ValidateSchemaEnvelope(
					Archive, Data, DataSize, SchemaView);
			if (SchemaResult != TsRepWireCompat::ESchemaEnvelopeResult::Valid)
			{
				UE_LOG(LogTsRepReplay, Error,
					TEXT("Rejected replay %s payload: schema envelope %s. Remote[Version=%u Count=%u Fingerprint=0x%016llX] Local[Count=%d Fingerprint=0x%016llX]."),
					ScopeName,
					SchemaResult == TsRepWireCompat::ESchemaEnvelopeResult::Mismatch
						? TEXT("does not match") : TEXT("is malformed"),
					SchemaView.FormatVersion,
					SchemaView.PropertyCount,
					SchemaView.Fingerprint,
					Archive.GetPropertiesCount(),
					Archive.GetWireSchemaFingerprint());
				return false;
			}
			return Archive.SerializeDataToObject(
				const_cast<uint8*>(SchemaView.Payload),
				static_cast<uint32>(SchemaView.PayloadBytes),
				ReplayObject);
		};

		const FString ReplayFileName = FPaths::ProjectSavedDir() / TEXT("Demos") / Files[0];
		// Read Data from TsRepReplay File.
		ClientReplayInfo.Init(ReplayFileName);
		while (ClientReplayInfo.IsValid())
		{
			for (const auto& DataPair : ClientReplayInfo.Read(true))
			{
				void* PacketData = DataPair.Key;
				const SIZE_T PacketDataSize = DataPair.Value;
				TArray<TSharedPtr<FClientSideObjData>> ReceivedObjDataList;
				TArray<TSharedPtr<FClientSideRawData>> ReceivedRawDataList;
				// Handle Packet Data.
				FTsRep::Thread()[ERepFun_Main]->ClientReceivePacketData(PacketDataSize, static_cast<uint8*>(PacketData), ReceivedObjDataList, ReceivedRawDataList, true);
				// Obj-relative.
				for (auto& ObjDataPtr : ReceivedObjDataList)
				{
					if (const auto ObjData = ObjDataPtr.Get();
						ObjData->ActorGUID.IsValid())
					{
						auto& PairData = GetNetGUIDPairData(ObjData->ActorGUID);
						FString ObjName = PairData.ObjName;
						FString NetGUIDStr = FString::Printf(TEXT("NetGUID:%llu"), ObjData->ActorGUID.ObjectId);
							FString PacketIDStr = ObjData->PacketID > 0 ? FString::Printf(TEXT("PacketID:%hu"), ObjData->PacketID) : TEXT("");
						FString ComponentStr = TEXT("Actor");
						if (PairData.IsValid())
						{
							if (PairData.OuterNetGUID.IsValid())
							{
								NetGUIDStr += FString::Printf(TEXT(" OuterNetGUID:%llu"), PairData.OuterNetGUID.ObjectId);
								auto& OuterPairData = GetNetGUIDPairData(PairData.OuterNetGUID);
								if (OuterPairData.NetGUID.IsValid())
								{
									ObjName = OuterPairData.ObjName + ":" + ObjName;
									ComponentStr = TEXT("Component");
								}
							}
						}
						else
						{
							ObjName = TEXT("<NetGUID Not Found>");
						}
						ReplayObject->AppendDebugInfo(FString::Printf(TEXT("ObjName:%s ObjType:%s %s %s DataSize:%llu"), *ObjName, *ComponentStr, *NetGUIDStr, *PacketIDStr, ObjData->DataSize));
						if (!ApplyPropertyPayload(
							GetTsRepArchive(ObjData->ActorGUID),
							ObjData->Data,
							ObjData->DataSize,
							TEXT("object")))
						{
							UE_LOG(LogTsRepReplay, Warning, TEXT("Failed to Serialized Obj[%llu, %llu, %s]."), ObjData->ActorGUID.ObjectId, ObjData->DataSize, *ObjData->DebugInfo)
						}
					}
				}
				// Raw Data.
				for (auto& RawDataPtr : ReceivedRawDataList)
				{
					switch (const auto RawData = RawDataPtr.Get();
						RawData->RawDataType)
					{
					case EServerRawDataType::DataType_Global:
						{
							ReplayObject->AppendDebugInfo(FString::Printf(TEXT("ObjName:[Global Data] ObjType:Global PacketID:%d DataSize:%d"), RawDataPtr->PacketID, RawDataPtr->DataSize));
							ApplyPropertyPayload(
								*FTsRep::Instance().GlobalRepArchive(),
								RawData->Data,
								RawData->DataSize,
								TEXT("global"));
						}
						break;
					case EServerRawDataType::DataType_PlayerSpecify:
					case EServerRawDataType::DataType_PlayerSpecify_Reliable:
						{
							ReplayObject->AppendDebugInfo(FString::Printf(TEXT("ObjName:[Player Specific Data] ObjType:Player PacketID:%d DataSize:%d"), RawDataPtr->PacketID, RawDataPtr->DataSize));
							ApplyPropertyPayload(
								*FTsRep::Instance().SharedPrivateRepArchive(),
								RawData->Data,
								RawData->DataSize,
								TEXT("player"));
						}
						break;
					case EServerRawDataType::DataType_RPC_Client:
					case EServerRawDataType::DataType_RPC_Client_Reliable:
					case EServerRawDataType::DataType_RPC_ObjClient:
					case EServerRawDataType::DataType_RPC_ObjClient_Reliable:
					case EServerRawDataType::DataType_RPC_ObjClient1B:
					case EServerRawDataType::DataType_RPC_ObjClient1B_Reliable:
					case EServerRawDataType::DataType_RPC_ObjClient2B:
					case EServerRawDataType::DataType_RPC_ObjClient2B_Reliable:
					case EServerRawDataType::DataType_RPC_ObjNetMulticast:
					case EServerRawDataType::DataType_RPC_ObjNetMulticast_Reliable:
					case EServerRawDataType::DataType_RPC_ObjNetMulticast1B:
					case EServerRawDataType::DataType_RPC_ObjNetMulticast1B_Reliable:
					case EServerRawDataType::DataType_RPC_ObjNetMulticast2B:
					case EServerRawDataType::DataType_RPC_ObjNetMulticast2B_Reliable:
					case EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast:
					case EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast_Reliable:
					case EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast1B:
					case EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast1B_Reliable:
					case EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast2B:
					case EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast2B_Reliable:
						{
							uint16 OutMsgId;
							TArray<uint8> OutBuffer;
							FNetworkGUID OutObjGUID;
							if (FTsRepRPCArchive::SerializeFromRawData(RawData->Data, RawData->DataSize, RawData->RawDataType, OutMsgId, OutBuffer, OutObjGUID))
							{
								FString ObjName = TEXT("Global");
								FString FunName = TEXT("");
								if (OutObjGUID.IsValid())
								{
									if (auto& PairData = GetNetGUIDPairData(OutObjGUID);
										PairData.IsValid())
									{
										ObjName = FString::Printf(TEXT("%s"), *PairData.ObjName);
										const UClass* ObjClass = PairData.GetClass();
										if (ObjClass)
										{
											ObjName = ObjClass->GetName();
										}
										if (const auto* RPCFunction = FTsRepRPCArchive::GetFunctionByMsgId(ObjClass, OutMsgId);
											Ensure(RPCFunction))
										{
											FunName = RPCFunction->GetName();
										}
									}
									else
									{
										ObjName = FString::Printf(TEXT("<NetGUID Not Found(%llu:%d)>"), OutObjGUID.ObjectId, OutMsgId);
									}
								}
								// Header
								check(!ObjName.IsEmpty())
								ReplayObject->AppendDebugInfo(FString::Printf(TEXT("ObjName:%s-%s ObjType:RPC DataSize:%d MsgId:%d RPCType:%d"), *ObjName, *FunName, RawData->DataSize, OutMsgId, (int32)RawData->RawDataType));
								// Body
								if (!FServerRawDataTypeHelper_IsObjBoundRPC(RawData->RawDataType))
								{
									// Do nothing, cannot de-serialized by ReplayObject.
								}
							}
							else
							{
								ReplayObject->AppendDebugInfo(FString::Printf(TEXT("<Serialization Failed for %s> DataSize: %d"), *UEnum::GetValueAsString(RawData->RawDataType), RawData->DataSize));
							}
						}
						break;
					default: check(0);
					}
				}
				FMemory::Free(PacketData);
			}
		}
	}
	else
	{
		UE_LOG(LogTsRepReplay, Error, TEXT("No Replay File Exists."))
	}
}

void FTsRepReplayReader::SaveToFile()
{
	LoadRecentNetTypeCache();

	LoadRecentNetGUIDLookupMapCache();

	LoadRecentDemoReplay();

	const FDateTime Now = FDateTime::Now();
	const FString DateTimeString = Now.ToString(TEXT("%Y%m%d_%H%M%s"));
	const FString Filename = FPaths::ProjectSavedDir() / TEXT("Profiling") / TEXT("Rep") / FString::Printf(TEXT("replicated_properties_%d_%s.log"), FTsRep::Cache().DSPort, *DateTimeString);
	FFileHelper::SaveStringToFile(*ReplayObject->ToString(), *Filename);
}

FString FTsRepReplayReader::ToString()
{
	FString RetStr = FString::Printf(TEXT("%s \n"), ANSI_TO_TCHAR(__FUNCTION__));
	for (int32 i = 0; i < NetTypeDataList.Num(); ++i)
	{
		auto& NetTypeData = NetTypeDataList[i];
		RetStr.Append(FString::Printf(TEXT("[%d] %s \n"), i + 1, *NetTypeData.ToString()));
	}
	RetStr.Append(FString::Printf(TEXT("[Replication Properties Details] \n %s"), *ReplayObject->ToString()));
	return RetStr;
}

FTsRepNetGUIDPairData& FTsRepReplayReader::GetNetGUIDPairData(const FNetworkGUID& InNetGUID)
{
	for (auto& Item : ObjectGUIDLookupMap)
	{
		if (Item.Value.NetGUID.ObjectId == InNetGUID.ObjectId)
		{
			return Item.Value;
		}
	}
	static FTsRepNetGUIDPairData EmptyData;
	return EmptyData;
}

FTsRepArchive& FTsRepReplayReader::GetTsRepArchive(const FNetworkGUID& InNetGUID)
{
	for (auto& Item : ObjectGUIDLookupMap)
	{
		if (Item.Value.NetGUID == InNetGUID && ObjTsRepArchiveList.Contains(Item.Key))
		{
			return ObjTsRepArchiveList[Item.Key];
		}
	}
	static FTsRepArchive SEmptyTsRepArchive;
	return SEmptyTsRepArchive;
}

FString UTsReplayObject::ToString() const
{
	FString RetStr;
	for (auto& Item : OutResultList)
	{
		RetStr.Append(FString::Printf(TEXT("[%d] %s \n"), Item.Key, *Item.Value));
	}
	return RetStr;
}

void UTsReplayObject::AppendDebugInfo(const FString& InStr)
{
	OutResultList.Add(TPair<int32, FString>(OutResultList.Num(), *InStr));
}

void UTsReplayObject::ProcessEvent(UFunction* Function, void* Params)
{
	FFrame NewStack(this, Function, Params, nullptr, Function->ChildProperties);
	OutResultList.Add(TPair<int32, FString>(OutResultList.Num(), *FTsRepUtils::StackToString(NewStack, Function)));
}

bool UTsReplayObject::ExecuteDelegate(const FString& Key, void* Value, ETsNetSerializationParamType Type, int32 DataSize)
{
	FString ValueStr;
	switch (Type)
	{
	case NS_Number:
		{
			ValueStr = FString::Printf(TEXT("%f"), *static_cast<double*>(Value));
			break;
		}
	case NS_BigInt:
		{
			ValueStr = FString::Printf(TEXT("%lld"), *static_cast<int64*>(Value));
			break;
		}
	case NS_BigUInt:
		{
			ValueStr = FString::Printf(TEXT("%llu"), *static_cast<uint64*>(Value));
			break;
		}
	case NS_String:
		{
			ValueStr = FString::Printf(TEXT("%s"), **static_cast<FString*>(Value));
			break;
		}
	case NS_Bool:
		{
			ValueStr = FString::Printf(TEXT("%s"), *static_cast<bool*>(Value) ? TEXT("true") : TEXT("false"));
			break;
		}
	case NS_Vector:
		{
			ValueStr = FString::Printf(TEXT("%s"), *static_cast<FVector*>(Value)->ToString());
			break;
		}
	case NS_Rotation:
		{
			ValueStr = FString::Printf(TEXT("%s"), *static_cast<FRotator*>(Value)->ToString());
			break;
		}
	case NS_Struct:
	case NS_UStruct:
	case NS_FRepMovement:
		{
			const auto BufferData = static_cast<TArray<uint8>*>(Value);
			FString JsonStr;
			if (Type == NS_Struct)
			{
				const auto Char = reinterpret_cast<const char*>(BufferData->GetData());
				JsonStr = FString(BufferData->Num(), Char);
				JsonStr = JsonStr.IsEmpty() ? JsonStr : FString::Printf(TEXT(" \n \t \t %s"), *JsonStr);
			}
			ValueStr = FString::Printf(TEXT("%s"), *JsonStr);
			break;
		}
	case NS_Object:
		{
			if (auto NetDriver = Cast<UNetDriver>(FTsRep::Cache().NetDriver); NetDriver && NetDriver->GuidCache.IsValid())
			{
				uint64 OutObjectId = *static_cast<uint64*>(Value);
				FNetworkGUID OutNetGUID;
				OutNetGUID.ObjectId = OutObjectId;
				UObject* OutObject = NetDriver->GuidCache->GetObjectFromNetGUID(OutNetGUID, false);
				if (OutObject)
				{
					ValueStr = FString::Printf(TEXT("%s"), *OutObject->GetName());
				}
			}
			break;
		}
	default: ;
	}
	AppendDebugInfo(FString::Printf(TEXT("\t -\tProperty:%s Type:%s DataSize:%d  Value:%s"),
		*Key,
		*UEnum::GetValueAsString(Type),
		DataSize,
		*ValueStr));
	return true;
}

void UTsReplayObject::Ack(const FTsRepArchive* InTsRepArchive, const uint64 NewPlayer, uint8 PropertyIndex)
{

}
