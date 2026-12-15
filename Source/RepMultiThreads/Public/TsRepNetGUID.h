// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "UObject/WeakObjectPtr.h"
#include "Misc/NetworkGuid.h"

#define UNIVERSAL_NETGUID uint64

/**
 * Explicit layout flags for the NetGUID-mapping wire payloads (FTsRepNetGUIDData and
 * FTsRepWriter/Reader_Universal_ObjNetGUID).
 *
 * These replace the old implicit rule where the payload shape was inferred from the *content* of
 * the object-path string (`ObjName.Contains("/")` decided both "is this an archetype" and
 * "does a transform follow"). Inferring layout from payload content meant the transform silently
 * disappeared whenever the name form changed, and it made a debug-looking FString load-bearing.
 * The flags are now stated on the wire so the reader never has to guess.
 */
enum class ETsRepNetGUIDPayloadFlags : uint8
{
	None = 0,
	// The object path is an archetype package path ("/" form) that a class can be spawned from,
	// rather than a sub-object / world name that is resolved by name.
	IsArchetype = 1 << 0,
	// Location + Rotation follow. Previously inferred from the path containing '/'.
	HasTransform = 1 << 1,
};
ENUM_CLASS_FLAGS(ETsRepNetGUIDPayloadFlags);

struct REPMULTITHREADS_API FTsRepNetGUIDData
{
	FTsRepNetGUIDData(uint16 InDSPort, FNetworkGUID InOuterNetGUID, FNetworkGUID InNetGUID, const FString& InObjName, FVector InObjLocation = FVector::Zero(), FRotator InObjRotation = FRotator::ZeroRotator);
	~FTsRepNetGUIDData();
	void* GetData() const;
	SIZE_T GetDataSize() const;
	uint64 ToPlayerUniqueId = 0;
	void* Data = nullptr;
	SIZE_T DataSize = 0;
};

struct REPMULTITHREADS_API FTsRepNetGUIDInfo
{
	TWeakObjectPtr<> Obj;
	TSet<uint64> AckedPlayerUniqueIds;
	TMap<uint64, int32> PlayerTryCounts;
	FVector ObjLocation;
};

struct REPMULTITHREADS_API FTsRepNetGUID
{
	void ServerAcked(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const uint64 InPlayerUniqueId);
	void ServerNotAcked(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const uint64 InPlayerUniqueId);
	void ServerNotAcked(const uint16 InFromDSPort);
	void SaveLocation(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const FVector& InObjLocation);
	FVector GetLocation(const uint16 InFromDSPort, const FNetworkGUID InNetGUID) const;
	bool IsAcked(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const uint64 InPlayerUniqueId) const;
	bool IsTryCountLimitReached(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const uint64 InPlayerUniqueId) const;
	int32 IncreaseTryCount(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const uint64 InPlayerUniqueId);
	static int32 GetTryCountMax();
	static bool Read(uint8* InBuffer, SIZE_T InBufferSize, uint16& OutDSPort, FNetworkGUID& OutOuterNetGUID, FNetworkGUID& OutNetGUID, FVector& OutLocation, FRotator& OutRotation, FString& OutObjectPathName);
	UObject* GetObjectFromNetGUID(const uint16 InDSPort, const FNetworkGUID InNetGUID);
	FNetworkGUID GetNetGUIDFromObject(const uint16 InDSPort, const UObject* InObj) const;
	bool HandleReaderData(uint16 InDSPort, FNetworkGUID InOuterNetGUID, FNetworkGUID InNetGUID, const FVector& InLocation, const FRotator& InRotation, const FString& InObjectPathName);
	void CacheNetGUID(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, UObject* InObj);
	void Clear(const uint64 InPlayerUniqueId);
	void Clear();
	void RemoveAll(const uint16 InFromDSPort);
	void RemoveAllForSession(uint16 InFromDSPort, uint32 ExpectedSessionGeneration,
		uint64 ExpectedWireSessionId, bool bReplay);
	void Remove(const FNetworkGUID InNetGUID);
	void Remove(uint16 InFromDSPort, FNetworkGUID InNetGUID) const;
	void RemoveForSession(uint16 InFromDSPort, FNetworkGUID InNetGUID,
		uint32 ExpectedSessionGeneration, uint64 ExpectedWireSessionId, bool bReplay) const;
	void RemoveByObject(const UObject* InObj);
	void InnerRemove(const uint16 InFromDSPort, const FNetworkGUID InNetGUID);
	bool Check(const uint16 InFromDSPort, const FNetworkGUID InNetGUID, const UObject* InObj);
	bool ContainsPlayer(const uint64 InPlayerUniqueId) const;
	FString ToString() const;
	TMap<FNetworkGUID, FTsRepNetGUIDInfo>& GetNetGUIDInfo(const uint16 InDSPort);
	void RemoveNetGUIDInfo(const uint16 InDSPort);

	static UNIVERSAL_NETGUID ToUniversalNetGUID(const uint16 InDSPort, const FNetworkGUID& InNetGUID);

	// Client Side.
	void ClientNotAcked(const uint16 InDSPort, const FNetworkGUID& InNetGUID);
	bool IsNetGUIDRecentlyNotAcked(const uint16 InDSPort, const FNetworkGUID& InNetGUID, double MinDeltaSeconds = -1.0) const;
private:
	TMap<uint16, TMap<FNetworkGUID, FTsRepNetGUIDInfo>> NetGUIDObjLookup;
	// Client Side.
	TMap<UNIVERSAL_NETGUID, double> NotAckedNetGUIDLookup;
};
