// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "CoreMinimal.h"
#include "Misc/NetworkGuid.h"
#include "TsRepArchive.h"
#include "Structs/ISerializableNetData.h"

struct REPMULTITHREADS_API FTsRepDeNetGUIDData
{
    uint32 ObjUniqueId;
};

struct REPMULTITHREADS_API FTsRepNetGUIDPairData : public ISerializableNetData
{
    uint64 OwnerPlayerUniqueId = 0;
    uint16 DSPort = 0;
    FNetworkGUID OuterNetGUID;
    FNetworkGUID NetGUID;
    // NOT a debug field despite the name: this is the archetype package path, and it carries real
    // class identity. GetClass() parses it into "<path>.<asset>_C", the client turns it into a
    // spawn on the cross-DS path, and sub-object resolution matches on its clean filename. Do not
    // try to compile it out of Shipping - see the comments on Write() below.
    FString ObjName = TEXT("");
    bool bAlwaysRelevant = false;
    bool bOnlyRelevancyToOwner = false;
    double NetCullDistanceSquared = 0.f;
    FString DebugStr = TEXT("");
	TSet<FNetworkGUID> ChildNetGUIDs;
    //bool bHasObjLocation = false;
	/*void SaveObjLocation(const FVector& InObjLocation)
	{
		bHasObjLocation = true;
		ObjLocation = InObjLocation;
	}
    FVector& GetObjLocation()
    {
        return ObjLocation;
    }*/
    //FRotator ObjRotation;
    TSet<uint64> PlayersHasRelevancy;
    static FTsRepNetGUIDPairData Empty()
    {
		static TSet<FNetworkGUID> sEmptyChildNetGUIDs;
        return FTsRepNetGUIDPairData { 0, 0, FNetworkGUID(), FNetworkGUID(), TEXT(""), false, false, 0.f, TEXT("") };
    }
    void Write(FTsRepWriter& InWriter) const;
    void Read(FTsRepReader& InReader);
    UClass* GetClass() const;
    bool IsValid() const
    {
        return NetGUID.IsValid();
    }
    bool HasConnection() const
    {
        return OwnerPlayerUniqueId > 0;
    }
    FString ToString() const
    {
        return FString::Printf(
            TEXT("ObjName: [%s, %s] | NetGUID: %llu | OuterNetGUID: %llu | OwnerPlayerUniqueId: %llu | DSPort: %u | AlwaysRelevant: %s | OnlyRelevancyToOwner: %s | NetCullDistanceSquared: %.2f | ChildNetGUIDs: %d | PlayersHasRelevancy: %d"),
            *ObjName,
            *DebugStr,
            NetGUID.ObjectId,
            OuterNetGUID.ObjectId,
            OwnerPlayerUniqueId,
            DSPort,
            bAlwaysRelevant ? TEXT("true") : TEXT("false"),
            bOnlyRelevancyToOwner ? TEXT("true") : TEXT("false"),
            NetCullDistanceSquared,
            //bHasObjLocation ? TEXT("true") : TEXT("false"),
            //*ObjLocation.ToString(),
            ChildNetGUIDs.Num(),
            PlayersHasRelevancy.Num()
        );
    }
    /*
    void SetLocation(const FVector& InLocation)
    {
        ObjLocation = InLocation;
    }
    void SetRotation(const FRotator& InRotation)
    {
        ObjRotation = InRotation;
    }*/
    FTsRepNetGUIDPairData& operator=(const FTsRepNetGUIDPairData& Other)
    {
        if (this != &Other)
        {
            OwnerPlayerUniqueId = Other.OwnerPlayerUniqueId;
            DSPort = Other.DSPort;
            OuterNetGUID = Other.OuterNetGUID;
            NetGUID = Other.NetGUID;
            ObjName = Other.ObjName;
            //ObjLocation = Other.ObjLocation;
            //ObjRotation = Other.ObjRotation;
            bAlwaysRelevant = Other.bAlwaysRelevant;
            bOnlyRelevancyToOwner = Other.bOnlyRelevancyToOwner;
			NetCullDistanceSquared = Other.NetCullDistanceSquared;
            DebugStr = Other.DebugStr;
        }
        return *this;
    }

    FTsRepNetGUIDPairData& operator=(FTsRepNetGUIDPairData& Other)
    {
		operator=(const_cast<const FTsRepNetGUIDPairData&>(Other));
		return *this;
    }

    bool operator==(const FTsRepNetGUIDPairData& Other) const
    {
        return OwnerPlayerUniqueId == Other.OwnerPlayerUniqueId &&
               DSPort == Other.DSPort &&
               OuterNetGUID == Other.OuterNetGUID &&
               NetGUID == Other.NetGUID;
    }
    FTsRepNetGUIDPairData()
    {
    }
    // Constructor to allow initializer list usage
    FTsRepNetGUIDPairData(
        uint64 InOwnerPlayerUniqueId,
        uint16 InDSPort,
        const FNetworkGUID& InOuterNetGUID,
        const FNetworkGUID& InNetGUID,
        const FString& InObjName,
        bool InAlwaysRelevant = false,
        bool InOnlyRelevancyToOwner = false,
		double InNetCullDistanceSquared = 0.f,
		const FString& InDebugStr = TEXT("")
    )
        : OwnerPlayerUniqueId(InOwnerPlayerUniqueId)
        , DSPort(InDSPort)
        , OuterNetGUID(InOuterNetGUID)
        , NetGUID(InNetGUID)
        , ObjName(InObjName)
        , bAlwaysRelevant(InAlwaysRelevant)
        , bOnlyRelevancyToOwner(InOnlyRelevancyToOwner)
        , NetCullDistanceSquared(InNetCullDistanceSquared)
        , DebugStr(InDebugStr)
        //, ObjLocation(InObjLocation)
        //, ObjRotation(InObjRotation)
    {}
private:
    //FVector ObjLocation = FVector::Zero();
};

struct REPMULTITHREADS_API FObjNetGUIDPairData
{
    uint32 ObjUniqueId;
    FTsRepNetGUIDPairData PairData;
};

struct REPMULTITHREADS_API FObjNetGUIDBatchPairData
{
    uint32 ObjUniqueId;
    TArray<FTsRepNetGUIDPairData> PairDatas;
};
