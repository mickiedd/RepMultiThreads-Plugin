// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "TsRepThread.h"
#include "TsRepArchive.h"
#include "TsRep.h"
#include "TsRepReplay.generated.h"

UCLASS()
class UTsReplayObject : public UObject, public ITsRepExecObject
{
	GENERATED_BODY()
public:
	FString ToString() const;
	void AppendDebugInfo(const FString& InStr);
	virtual void ProcessEvent(UFunction* Function, void* Params) override;
protected:
	virtual FTsRepArchive* GetTsRepArchive() override { return nullptr; }
	virtual bool ExecuteRPC(const uint16 InMsgId, const TArray<uint8>& InBuffer) override { return false; }
	virtual bool ExecuteRPC(const FNetworkGUID& InObjGUID, const uint16 InMsgId, const TArray<uint8>& InBuffer) override { return false; }
	virtual bool ExecuteRawData(const uint16 InFromDSPort, const uint16 InMsgId, const TArray<uint8>& InBuffer) override { return false; }
	virtual bool ExecuteDelegate(const FString& Key, void* Value, ETsNetSerializationParamType Type, int32 DataSize) override;
	virtual void Ack(const FTsRepArchive* InTsRepArchive, const uint64 NewPlayer, uint8 PropertyIndex) override;
	virtual uint64 GetReplayNetGUID() override { return 0; }
	virtual void SetReplayNetGUID(const FNetworkGUID& InNetGUID) override { }
	virtual bool IsFromOtherWorld() override { return false; }
	virtual bool IsRegisterFinish() { return false; }
	virtual void MarkFromOtherWorld(bool Value) override { }
	virtual void MarkRegisterFinish() override { }
	virtual void UnRegister() override { }
	virtual bool IsPropertyFinishRegistered() override { return false; }
	virtual void SetPropertyFinishRegistered() override { }
	virtual void SetDebugStr(const FString& InStr) override { }
	virtual FString GetDebugStr() override { return FString(); }
	virtual void TickCompare() override { }
	virtual bool IsReplicated() const override { return false; }
	virtual bool IsObjNetGUIDRegistered(UObject* InObj) override { return false; };
	virtual void SetObjNetGUIDRegistered(UObject* InObj) override {};
	virtual TArray<FBlueprintVariableRepData>& GetBPReps() { static TArray<FBlueprintVariableRepData> sEmptyRet; return sEmptyRet; }
private:
	TArray<TPair<int32, FString>> OutResultList;
};

USTRUCT()
struct REPMULTITHREADS_API FTsRepReplayReader
{
	GENERATED_BODY()

	~FTsRepReplayReader();

	static TArray<uint8> LoadBinFile(const FString& BinExt);

	void LoadRecentNetTypeCache();

	void LoadRecentNetGUIDLookupMapCache();

	void LoadRecentDemoReplay();

	void SaveToFile();

	FString ToString();

private:

	FTsRepNetGUIDPairData& GetNetGUIDPairData(const FNetworkGUID& InNetGUID);
	FTsRepArchive& GetTsRepArchive(const FNetworkGUID& InNetGUID);

	TMap<int32, FServerAddNetTypeData> NetTypeDataList;
	TMap<OBJECT_UNIQUE_TYPE, FTsRepNetGUIDPairData> ObjectGUIDLookupMap;
	TMap<uint64, FTsRepArchive> ObjTsRepArchiveList;

	FClientSideReplayInfo ClientReplayInfo = { };

	// Hold a UObject to Extract Data Buffer.
	UPROPERTY()
	UTsReplayObject* ReplayObject = nullptr;
};
