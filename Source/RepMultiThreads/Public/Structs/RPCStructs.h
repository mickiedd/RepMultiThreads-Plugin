// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "CoreMinimal.h"
#include "TsRepRPCArchive.h"

// The debug string these carry is development-only tooling data that ends up in
// FTsRepRPCData::DebugStr; see TsRepDebugStr.h. It is the LAST constructor parameter, so the
// _TAIL macro flavour supplies the leading comma - brace-init sites must not write one.
struct FTsRPCData
{
	FTsRPCData(const uint64 InUniqueId, const uint16 InMsgId, const void* InData, const SIZE_T InDataSize, const ETsRPCReliability InReliability, const TArray<FTsRepNetGUIDPairData>& InNetGUIDs TSREP_DEBUG_STR_PARAM_TAIL);
	~FTsRPCData();
	uint64 UniqueId;
	uint16 MsgId;
	uint8* Data = nullptr;
	SIZE_T DataSize;
	ETsRPCReliability Reliability;
	TArray<FTsRepNetGUIDPairData> NetGUIDs;
	// Targeted RPC queues are drained asynchronously and can be overtaken by a priority-lane
	// connection replacement.  Non-zero values bind the queued producer to the exact endpoint
	// route that existed when it was enqueued; a zero generation binds it to the primary session
	// before its first secondary endpoint and may be promoted into that first route at drain time.
	uint64 EndpointGeneration = 0;
	uint64 PrimarySessionToken = 0;
#if !UE_BUILD_SHIPPING
	// Non-Shipping only; read through TSREP_DEBUG_STR_ARG by logs that survive into Shipping.
	FString DebugStr;
#endif
};

struct FTsRPCData2 : FTsRPCData
{
	FTsRPCData2(const uint64 InPlayerUniqueId, const uint64 InObjectUniqueId, const uint16 InMsgId, const void* InData, const SIZE_T InDataSize, const ETsRPCReliability InReliability, const TArray<FTsRepNetGUIDPairData>& InNetGUIDs TSREP_DEBUG_STR_PARAM_TAIL);
	uint64 PlayerUniqueId;
};

// Per-runnable ownership stamp for a player-specific RPC archive. Ownership includes both the
// primary session and the secondary-endpoint generation. Generation zero is the authenticated
// primary's pre-route window. It may be promoted, without clearing, into that primary's first
// published endpoint; every later endpoint generation is a hard archive boundary.
struct FTsRPCArchivePrimarySessionBinding
{
	template <typename ResetArchiveType>
	bool PrepareForRoute(
		const uint64 InPrimarySessionToken,
		const uint64 InEndpointGeneration,
		const bool bAllowPreRoutePromotion,
		ResetArchiveType&& ResetArchive)
	{
		if (InPrimarySessionToken == 0)
		{
			return false;
		}
		if (PrimarySessionToken == InPrimarySessionToken &&
			EndpointGeneration == InEndpointGeneration)
		{
			return false;
		}
		// A generation-zero item is older/less specific than an already-bound route from the
		// same primary. Never let delayed pre-route work clear or downgrade that route owner.
		// The lifecycle gate normally resolves such work to the first endpoint generation, but
		// keeping the binding monotonic makes this helper safe at every call site.
		if (PrimarySessionToken == InPrimarySessionToken &&
			InEndpointGeneration == 0 && EndpointGeneration != 0)
		{
			return false;
		}
		if (PrimarySessionToken == InPrimarySessionToken &&
			EndpointGeneration == 0 && InEndpointGeneration != 0 &&
			bAllowPreRoutePromotion)
		{
			EndpointGeneration = InEndpointGeneration;
			return false;
		}

		ResetArchive();
		PrimarySessionToken = InPrimarySessionToken;
		EndpointGeneration = InEndpointGeneration;
		return true;
	}

	bool IsOwnedBy(
		const uint64 InPrimarySessionToken,
		const uint64 InEndpointGeneration) const
	{
		return InPrimarySessionToken != 0 &&
			PrimarySessionToken == InPrimarySessionToken &&
			EndpointGeneration == InEndpointGeneration;
	}

	// Reports whether this binding directly matches the route being cleaned. Once the caller's outer
	// lifecycle lease is validated, a false result identifies stale diagnostic state rather than a
	// reason to retain the archive: the lease proves that no live successor owns this player id.
	// A legacy/unbound archive matches conservatively; a failed replacement primary may also match its
	// generation-zero archive, and a distinct zero-route cleanup may retire all older state.
	bool CanResetForCleanup(
		const uint64 InEndpointPrimarySessionToken,
		const uint64 InEndpointGeneration,
		const uint64 InCleanupPrimarySessionToken) const
	{
		// A zero-generation cleanup is a distinct, primary-scoped lease used when a primary
		// disconnects without ever publishing an endpoint. The surrounding lifecycle gate proves
		// that this primary is still latest and inactive, so every older archive for this player is
		// stale and may be retired as well.
		if (InEndpointGeneration == 0 &&
			InEndpointPrimarySessionToken == 0 &&
			InCleanupPrimarySessionToken != 0)
		{
			return true;
		}
		return PrimarySessionToken == 0 ||
			(PrimarySessionToken == InEndpointPrimarySessionToken &&
				(EndpointGeneration == 0 || EndpointGeneration == InEndpointGeneration)) ||
			(PrimarySessionToken == InCleanupPrimarySessionToken &&
				EndpointGeneration == 0);
	}

	uint64 GetPrimarySessionToken() const { return PrimarySessionToken; }
	uint64 GetEndpointGeneration() const { return EndpointGeneration; }

private:
	uint64 PrimarySessionToken = 0;
	uint64 EndpointGeneration = 0;
};

struct FTsRPCAckData
{
	uint16 RPCPacketID;
	uint64 PlayerUniqueId;
};
