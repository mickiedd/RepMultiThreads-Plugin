// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Misc/ScopeLock.h"

// Process lifetime namespace. Never reuse an issued value, including after a session retires.
// Exhaustion fails closed instead of wrapping onto a live or queued predecessor identity.
class FTsRepPlayerIdentityAllocator
{
public:
	explicit FTsRepPlayerIdentityAllocator(uint64 LastIssuedValue = 0) : LastIssued(LastIssuedValue) {}
	uint64 Allocate()
	{
		FScopeLock Lock(&Mutex);
		return LastIssued == MAX_uint64 ? 0 : ++LastIssued;
	}
private:
	FCriticalSection Mutex;
	uint64 LastIssued = 0;
};
