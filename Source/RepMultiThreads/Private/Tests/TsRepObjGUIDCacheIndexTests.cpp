// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Regression coverage for FObjGUIDCacheData's forward and derived indexes.
//
// Run via: Automation RunTests RepMultiThreads.ObjGUIDCache

#include "Misc/AutomationTest.h"
#include "TsRep.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	FNetworkGUID MakeCacheTestGUID(const uint64 ObjectId)
	{
		FNetworkGUID Guid;
		Guid.ObjectId = ObjectId;
		return Guid;
	}

	FTsRepNetGUIDPairData MakeCacheTestPair(
		const FNetworkGUID& NetGUID,
		const PLAYER_UNIQUE_TYPE Owner,
		const bool bAlwaysRelevant = false)
	{
		FTsRepNetGUIDPairData Pair;
		Pair.NetGUID = NetGUID;
		Pair.OwnerPlayerUniqueId = Owner;
		Pair.bAlwaysRelevant = bAlwaysRelevant;
		return Pair;
	}

	struct FScopedEmptyObjGUIDCache
	{
		FScopedEmptyObjGUIDCache()
		{
			FObjGUIDCacheData::Get().Empty();
		}

		~FScopedEmptyObjGUIDCache()
		{
			FObjGUIDCacheData::Get().Empty();
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepObjGUIDCache_RefreshReplacesDerivedIndexes,
	"RepMultiThreads.ObjGUIDCache.RefreshReplacesDerivedIndexes",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepObjGUIDCache_RefreshReplacesDerivedIndexes::RunTest(const FString&)
{
	FScopedEmptyObjGUIDCache ScopedCache;
	FObjGUIDCacheData& Cache = FObjGUIDCacheData::Get();
	constexpr OBJECT_UNIQUE_TYPE ObjectId = 910001;
	constexpr PLAYER_UNIQUE_TYPE OldOwner = 0x1111111111111111ull;
	constexpr PLAYER_UNIQUE_TYPE NewOwner = 0x2222222222222222ull;
	const FNetworkGUID OldGuid = MakeCacheTestGUID(920001);
	const FNetworkGUID NewGuid = MakeCacheTestGUID(920002);

	Cache.Set(ObjectId, MakeCacheTestPair(OldGuid, OldOwner, true));
	Cache.Set(ObjectId, MakeCacheTestPair(NewGuid, NewOwner, false));

	TestFalse(TEXT("The replaced NetGUID reverse entry is removed"), Cache.Contains(OldGuid));
	TestEqual(TEXT("The new NetGUID resolves to the object"), Cache.GetObjUniqueId(NewGuid), ObjectId);
	TestFalse(TEXT("The empty old owner bucket is removed"),
		Cache.PlayerAlwaysRelevancyObjUniqueIdLookupMap.Contains(OldOwner));
	const TSet<OBJECT_UNIQUE_TYPE>* NewOwnerObjects =
		Cache.PlayerAlwaysRelevancyObjUniqueIdLookupMap.Find(NewOwner);
	TestTrue(TEXT("The new owner bucket contains the object"),
		NewOwnerObjects && NewOwnerObjects->Contains(ObjectId));
	TestFalse(TEXT("Turning always-relevant off removes the derived membership"),
		Cache.ObjectUniqueIdAlwaysRelevancyList.Contains(ObjectId));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepObjGUIDCache_NetGUIDCollisionRetiresStaleObject,
	"RepMultiThreads.ObjGUIDCache.NetGUIDCollisionRetiresStaleObject",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepObjGUIDCache_NetGUIDCollisionRetiresStaleObject::RunTest(const FString&)
{
	FScopedEmptyObjGUIDCache ScopedCache;
	FObjGUIDCacheData& Cache = FObjGUIDCacheData::Get();
	constexpr OBJECT_UNIQUE_TYPE OldObjectId = 910011;
	constexpr OBJECT_UNIQUE_TYPE NewObjectId = 910012;
	constexpr PLAYER_UNIQUE_TYPE OldOwner = 0x3333333333333333ull;
	constexpr PLAYER_UNIQUE_TYPE NewOwner = 0x4444444444444444ull;
	const FNetworkGUID SharedGuid = MakeCacheTestGUID(920011);

	Cache.Set(OldObjectId, MakeCacheTestPair(SharedGuid, OldOwner, true));
	Cache.Set(NewObjectId, MakeCacheTestPair(SharedGuid, NewOwner));

	TestFalse(TEXT("A stale object cannot retain a forward entry for a reassigned NetGUID"),
		Cache.Contains(OldObjectId));
	TestTrue(TEXT("The replacement object has a forward entry"), Cache.Contains(NewObjectId));
	TestEqual(TEXT("The shared NetGUID resolves only to the replacement object"),
		Cache.GetObjUniqueId(SharedGuid), NewObjectId);
	TestFalse(TEXT("Retiring the stale object removes its empty owner bucket"),
		Cache.PlayerAlwaysRelevancyObjUniqueIdLookupMap.Contains(OldOwner));
	TestFalse(TEXT("Retiring the stale object removes its always-relevant membership"),
		Cache.ObjectUniqueIdAlwaysRelevancyList.Contains(OldObjectId));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepObjGUIDCache_RemoveIsSymmetricAndTargeted,
	"RepMultiThreads.ObjGUIDCache.RemoveIsSymmetricAndTargeted",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepObjGUIDCache_RemoveIsSymmetricAndTargeted::RunTest(const FString&)
{
	FScopedEmptyObjGUIDCache ScopedCache;
	FObjGUIDCacheData& Cache = FObjGUIDCacheData::Get();
	constexpr OBJECT_UNIQUE_TYPE ObjectA = 910021;
	constexpr OBJECT_UNIQUE_TYPE ObjectB = 910022;
	constexpr PLAYER_UNIQUE_TYPE OwnerA = 0x5555555555555555ull;
	constexpr PLAYER_UNIQUE_TYPE OwnerB = 0x6666666666666666ull;
	const FNetworkGUID GuidA = MakeCacheTestGUID(920021);
	const FNetworkGUID GuidB = MakeCacheTestGUID(920022);

	Cache.Set(ObjectA, MakeCacheTestPair(GuidA, OwnerA));
	Cache.Set(ObjectB, MakeCacheTestPair(GuidB, OwnerB));
	const FNetworkGUID AliasGuid = MakeCacheTestGUID(920023);
	Cache.ObjectUniqueIdLookupMap.Add(AliasGuid, ObjectA);
	Cache.Remove(ObjectA);

	TestFalse(TEXT("Removing by object id removes the forward entry"), Cache.Contains(ObjectA));
	TestFalse(TEXT("Removing by object id removes the reverse entry"), Cache.Contains(GuidA));
	TestFalse(TEXT("Removing by object id removes stale reverse aliases too"), Cache.Contains(AliasGuid));
	TestFalse(TEXT("Removing the only owned object erases the empty owner bucket"),
		Cache.PlayerAlwaysRelevancyObjUniqueIdLookupMap.Contains(OwnerA));
	const TSet<OBJECT_UNIQUE_TYPE>* OwnerBObjects =
		Cache.PlayerAlwaysRelevancyObjUniqueIdLookupMap.Find(OwnerB);
	TestTrue(TEXT("A different owner's index is left intact"),
		OwnerBObjects && OwnerBObjects->Contains(ObjectB));

	Cache.Remove(GuidB);
	TestFalse(TEXT("Removing by NetGUID removes the forward entry"), Cache.Contains(ObjectB));
	TestFalse(TEXT("Removing by NetGUID removes the reverse entry"), Cache.Contains(GuidB));
	TestFalse(TEXT("Removing by NetGUID also erases the empty owner bucket"),
		Cache.PlayerAlwaysRelevancyObjUniqueIdLookupMap.Contains(OwnerB));

	// Both destroy paths can report the same object; repeated cleanup must remain harmless.
	Cache.Remove(ObjectB);
	Cache.Remove(GuidB);
	TestEqual(TEXT("Repeated cleanup leaves both primary maps empty"), Cache.Num(), 0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepObjGUIDCache_PendingChildrenAndEmptyCleanup,
	"RepMultiThreads.ObjGUIDCache.PendingChildrenAndEmptyCleanup",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepObjGUIDCache_PendingChildrenAndEmptyCleanup::RunTest(const FString&)
{
	FScopedEmptyObjGUIDCache ScopedCache;
	FObjGUIDCacheData& Cache = FObjGUIDCacheData::Get();
	constexpr OBJECT_UNIQUE_TYPE ParentObjectId = 910031;
	constexpr PLAYER_UNIQUE_TYPE Owner = 0x7777777777777777ull;
	const FNetworkGUID ParentGuid = MakeCacheTestGUID(920031);
	const FNetworkGUID ChildGuid = MakeCacheTestGUID(920032);

	Cache.AddChild(ParentGuid, ChildGuid);
	TestTrue(TEXT("A child waits while its parent NetGUID is unresolved"),
		Cache.PendingChildNetGUIDMap.Contains(ParentGuid));
	Cache.Set(ParentObjectId, MakeCacheTestPair(ParentGuid, Owner, true));
	const FTsRepNetGUIDPairData* ParentPair = Cache.Find(ParentObjectId);
	TestTrue(TEXT("Resolving the parent attaches the pending child"),
		ParentPair && ParentPair->ChildNetGUIDs.Contains(ChildGuid));
	TestFalse(TEXT("The consumed pending-child bucket is removed"),
		Cache.PendingChildNetGUIDMap.Contains(ParentGuid));

	// Recreate every derived index and verify Empty() clears all of them, not only the two primary
	// maps. These containers otherwise retain allocations and stale ids across world teardown.
	Cache.AddChild(MakeCacheTestGUID(920099), ChildGuid);
	Cache.Empty();
	TestEqual(TEXT("Empty clears the forward map"), Cache.ObjectGUIDLookupMap.Num(), 0);
	TestEqual(TEXT("Empty clears the reverse map"), Cache.ObjectUniqueIdLookupMap.Num(), 0);
	TestEqual(TEXT("Empty clears owner buckets"), Cache.PlayerAlwaysRelevancyObjUniqueIdLookupMap.Num(), 0);
	TestEqual(TEXT("Empty clears always-relevant ids"), Cache.ObjectUniqueIdAlwaysRelevancyList.Num(), 0);
	TestEqual(TEXT("Empty clears unresolved child buckets"), Cache.PendingChildNetGUIDMap.Num(), 0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepObjGUIDCache_ResendLookupRepairsReverseDrift,
	"RepMultiThreads.ObjGUIDCache.ResendLookupRepairsReverseDrift",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepObjGUIDCache_ResendLookupRepairsReverseDrift::RunTest(const FString&)
{
	FScopedEmptyObjGUIDCache ScopedCache;
	FObjGUIDCacheData& Cache = FObjGUIDCacheData::Get();
	constexpr OBJECT_UNIQUE_TYPE ObjectId = 910041;
	const FNetworkGUID Guid = MakeCacheTestGUID(920041);
	Cache.Set(ObjectId, MakeCacheTestPair(Guid, 0x8888888888888888ull));
	Cache.ObjectUniqueIdLookupMap.Remove(Guid);

	bool bRepaired = false;
	TestEqual(TEXT("An unambiguous forward entry can recover the reverse lookup"),
		Cache.ResolveObjUniqueIdForResend(Guid, bRepaired), ObjectId);
	TestTrue(TEXT("Recovery reports that it repaired the reverse index"), bRepaired);
	TestEqual(TEXT("The repaired reverse index resolves normally"), Cache.GetObjUniqueId(Guid), ObjectId);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
