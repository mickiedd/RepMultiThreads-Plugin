// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// Pure policy for the existing tsrep.DebugSkipReplicateEnabled optimization. This policy may
// suppress only the periodic ReplicateActor call; it must never remove a priority-list entry.
// Keeping the latter invariant preserves saturation cursor advancement, destruction processing,
// and the channel close/unloaded-level path in UGameNetDriver::ProcessActor.
namespace TsRepNetInitialOnlyGate
{
enum class EResendState : uint8
{
	None,
	SinceCheckpoint,
	Other
};

// Classify every evaluation into exactly one terminal outcome. The ordering in Classify is
// intentional: cheap eligibility and initial-send checks run before channel/native-work probes,
// and a capture can verify Evaluations == the sum of these outcomes.
enum class EDecision : uint8
{
	RejectOptimizationDisabled,
	RejectActorNotNetInitialOnly,
	RejectNotTsRepActor,
	RejectNoChannel,
	RejectNotRecentlyRelevant,
	RejectTearOff,
	RejectChannelCleanup,
	RejectDestructionInfo,
	RejectInitialSend,
	RejectCheckpointInitialSend,
	RejectUnsupportedResend,
	RejectConnectionSaturated,
	RejectPostInitialComponent,
	RejectQueuedRpc,
	RejectKnownSubobject,
	SkipReplicateActor,
	Count
};

struct FInputs
{
	bool bOptimizationEnabled = false;
	bool bActorNetInitialOnly = false;
	bool bIsTsRepActor = false;
	bool bHasChannel = false;
	bool bChannelHasOpenPacket = false;
	bool bChannelOpenedForCheckpoint = false;
	bool bIsRecentlyRelevant = false;
	bool bTearOff = false;
	bool bNeedsChannelCleanup = false;
	bool bConnectionSaturated = false;
	bool bHasPostInitialComponentWork = false;
	bool bHasQueuedRpcWork = false;
	bool bHasKnownReplicatedSubobjects = false;
	bool bHasDestructionInfo = false;
	EResendState ResendState = EResendState::Other;
};

FORCEINLINE bool IsNetInitial(const FInputs& Inputs)
{
	if (!Inputs.bHasChannel)
	{
		return true;
	}
	if (Inputs.ResendState == EResendState::None && Inputs.bChannelHasOpenPacket)
	{
		return false;
	}
	if (Inputs.ResendState == EResendState::SinceCheckpoint)
	{
		return !Inputs.bChannelOpenedForCheckpoint;
	}
	return true;
}

FORCEINLINE EDecision Classify(const FInputs& Inputs)
{
	if (!Inputs.bOptimizationEnabled)
	{
		return EDecision::RejectOptimizationDisabled;
	}
	if (!Inputs.bActorNetInitialOnly)
	{
		return EDecision::RejectActorNotNetInitialOnly;
	}
	if (!Inputs.bIsTsRepActor)
	{
		return EDecision::RejectNotTsRepActor;
	}
	if (!Inputs.bHasChannel)
	{
		return EDecision::RejectNoChannel;
	}
	if (!Inputs.bIsRecentlyRelevant)
	{
		return EDecision::RejectNotRecentlyRelevant;
	}
	if (Inputs.bTearOff)
	{
		return EDecision::RejectTearOff;
	}
	if (Inputs.bNeedsChannelCleanup)
	{
		return EDecision::RejectChannelCleanup;
	}
	if (Inputs.bHasDestructionInfo)
	{
		return EDecision::RejectDestructionInfo;
	}

	if (Inputs.ResendState == EResendState::None)
	{
		if (!Inputs.bChannelHasOpenPacket)
		{
			return EDecision::RejectInitialSend;
		}
	}
	else if (Inputs.ResendState == EResendState::SinceCheckpoint)
	{
		if (!Inputs.bChannelOpenedForCheckpoint)
		{
			return EDecision::RejectCheckpointInitialSend;
		}
	}
	else
	{
		return EDecision::RejectUnsupportedResend;
	}

	if (Inputs.bConnectionSaturated)
	{
		return EDecision::RejectConnectionSaturated;
	}
	if (Inputs.bHasPostInitialComponentWork)
	{
		return EDecision::RejectPostInitialComponent;
	}
	if (Inputs.bHasQueuedRpcWork)
	{
		return EDecision::RejectQueuedRpc;
	}
	if (Inputs.bHasKnownReplicatedSubobjects)
	{
		return EDecision::RejectKnownSubobject;
	}
	return EDecision::SkipReplicateActor;
}

FORCEINLINE bool ShouldSkipReplicateActor(const FInputs& Inputs)
{
	return Classify(Inputs) == EDecision::SkipReplicateActor;
}
} // namespace TsRepNetInitialOnlyGate
