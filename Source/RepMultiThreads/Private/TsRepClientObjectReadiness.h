// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "Components/ActorComponent.h"
#include "GameFramework/Actor.h"

namespace TsRepClientObjectReadiness
{
	// Object-specific payloads are only safe to apply after the same lifecycle gate used by
	// ClientExecReceivedObjSpecificData. Keeping this predicate shared prevents the retry task from
	// waking merely because the UObject resolved and then exhausting its retry count before BeginPlay.
	inline bool IsReadyForApply(const UObject* Object)
	{
		if (!::IsValid(Object))
		{
			return false;
		}

		if (const UActorComponent* Component = Cast<UActorComponent>(Object))
		{
			return Component->HasBegunPlay();
		}

		if (const AActor* Actor = Cast<AActor>(Object))
		{
			return Actor->HasActorBegunPlay();
		}

		return false;
	}

	// A resolved object may still be waiting for its per-object replication schema. The
	// object-data retry must wait for both lifecycle readiness and schema registration. The
	// NetGUID acknowledgement marker is deliberately not part of this predicate: the queued
	// object-data snapshot is what can establish that marker after a partial delivery.
	inline bool IsReadyForObjSpecificRetry(const UObject* Object, const bool bPropertyFinishRegistered)
	{
		return IsReadyForApply(Object) && bPropertyFinishRegistered;
	}
}
