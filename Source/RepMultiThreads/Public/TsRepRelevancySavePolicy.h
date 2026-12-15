// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

/**
 * Pure policy used by the game-thread relevancy save path.
 *
 * DispatchAlways preserves the existing SavePlayerActorRelevancy contract: recovery, channel
 * creation and registration callers may intentionally re-submit an already-active pair.
 * EnsureActive is reserved for the per-frame recently-relevant hot path, where an already-active
 * pair only needs work when the owner's registered component revision changed.
 */
namespace TsRepRelevancySavePolicy
{
	enum class EMode : uint8
	{
		DispatchAlways,
		EnsureActive
	};

	struct FOwnerDecision
	{
		bool bDispatchActor = true;
		bool bScanComponents = true;
	};

	FORCEINLINE constexpr FOwnerDecision EvaluateOwner(
		const EMode Mode,
		const bool bActorAlreadyActive,
		const bool bHasCachedComponentRevision,
		const uint64 CachedComponentRevision,
		const uint64 CurrentComponentRevision)
	{
		if (Mode == EMode::DispatchAlways)
		{
			return { true, true };
		}

		return {
			!bActorAlreadyActive,
			!bActorAlreadyActive ||
				!bHasCachedComponentRevision ||
				CachedComponentRevision != CurrentComponentRevision
		};
	}

	FORCEINLINE constexpr bool ShouldDispatchComponent(
		const EMode Mode,
		const bool bComponentAlreadyActive)
	{
		return Mode == EMode::DispatchAlways || !bComponentAlreadyActive;
	}
}
