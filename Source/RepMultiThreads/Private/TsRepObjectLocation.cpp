// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRep.h"
#include "Misc/ScopeRWLock.h"

void FTsRepCache::RegisterObjectLocationLifetime(const OBJECT_UNIQUE_TYPE ObjectId)
{
	FWriteScopeLock Lock(ObjectLocationLifetimeLock);
	if (!ObjectLocationGenerations.Contains(ObjectId))
	{
		ObjectLocationGenerations.Add(ObjectId, ++ObjectLocationRegistrationSerial);
	}
}

void FTsRepCache::RetireObjectLocationLifetime(const OBJECT_UNIQUE_TYPE ObjectId)
{
	FWriteScopeLock Lock(ObjectLocationLifetimeLock);
	ObjectLocationGenerations.Remove(ObjectId);
	ObjLocationList.Remove(ObjectId);
}

void FTsRepCache::RemoveRetiredObjectLocation(const OBJECT_UNIQUE_TYPE ObjectId)
{
	FReadScopeLock Lock(ObjectLocationLifetimeLock);
	// EndPlay is authoritative. A delayed worker removal must not erase a replacement's location.
	if (!ObjectLocationGenerations.Contains(ObjectId))
	{
		ObjLocationList.Remove(ObjectId);
	}
}

FTsRepObjectLocationLifetime FTsRepCache::CaptureObjectLocationLifetime(const OBJECT_UNIQUE_TYPE ObjectId) const
{
	FReadScopeLock Lock(ObjectLocationLifetimeLock);
	if (const uint64* Generation = ObjectLocationGenerations.Find(ObjectId))
	{
		return { *Generation, ObjectLocationRegistrationSerial };
	}
	return {};
}

bool FTsRepCache::TrySaveObjectLocation(const OBJECT_UNIQUE_TYPE ObjectId,
	const FTsRepObjectLocationLifetime& Lifetime, const FVector_NetQuantize& Location,
	const TSet<OBJECT_UNIQUE_TYPE>& ComponentIds)
{
	FReadScopeLock Lock(ObjectLocationLifetimeLock);
	const uint64* Generation = ObjectLocationGenerations.Find(ObjectId);
	if (!Generation || Lifetime.Generation == 0 || *Generation != Lifetime.Generation)
	{
		return false;
	}
	// Hold the lifetime lock through every write. Teardown either removes these writes afterward,
	// or wins first and makes this update fail; checking presence and then writing is insufficient.
	ObjLocationList.AddOrAssign(ObjectId, Location);
	for (const OBJECT_UNIQUE_TYPE ComponentId : ComponentIds)
	{
		const uint64* ComponentGeneration = ObjectLocationGenerations.Find(ComponentId);
		// A stale worker child index must not revive a retired component or touch a replacement
		// registered after this movement was queued, even while the parent remains alive.
		if (ComponentGeneration && *ComponentGeneration <= Lifetime.RegistrationSerial)
		{
			ObjLocationList.AddOrAssign(ComponentId, Location);
		}
	}
	return true;
}

void FTsRepCache::ResetObjectLocationLifetimes()
{
	FWriteScopeLock Lock(ObjectLocationLifetimeLock);
	ObjectLocationGenerations.Empty();
	ObjLocationList.Empty();
}
