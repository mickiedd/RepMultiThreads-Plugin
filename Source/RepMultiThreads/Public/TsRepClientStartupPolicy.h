// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "TsRepClientHandshakePolicy.h"
#include "TsRepEndpoint.h"

namespace TsRepClientStartupPolicy
{
	inline bool CanApplySnapshot(uint32 ExpectedGeneration, uint64 ExpectedPrimaryToken,
		uint32 CurrentGeneration, uint64 CurrentPrimaryToken, bool bStartupFailed)
	{
		return ExpectedPrimaryToken != 0 && ExpectedPrimaryToken == CurrentPrimaryToken &&
			ExpectedGeneration == CurrentGeneration && !bStartupFailed;
	}

	inline bool CanReuseSocket(const FTsRepEndpointKey& Current, uint16 CurrentDSPort,
		const FTsRepEndpointKey& Requested, uint16 RequestedDSPort)
	{
		return Current == Requested && CurrentDSPort == RequestedDSPort;
	}

	inline void ClearFailedHandshake(TsRepClientHandshakePolicy::FEndpointHandshakeState& State)
	{
		// Startup failure retires the credential as well as its pending proof/socket generation.
		State = TsRepClientHandshakePolicy::FEndpointHandshakeState{};
	}

	inline bool CanCloseFailedPrimary(uint64 ExpectedToken, uint64 CurrentToken, bool bAlreadyClosed)
	{
		return ExpectedToken != 0 && ExpectedToken == CurrentToken && !bAlreadyClosed;
	}

	inline bool CanUsePrimaryEndpoint(uint64 EndpointPrimaryToken, uint64 CurrentPrimaryToken, bool bStartupFailed)
	{
		return EndpointPrimaryToken != 0 && EndpointPrimaryToken == CurrentPrimaryToken && !bStartupFailed;
	}

	inline bool CanDeliverReconnectRecovery(uint32 ExpectedRecoveryGeneration,
		uint32 CurrentRecoveryGeneration, uint32 FailedGeneration, uint32 DeliveredFailureGeneration,
		uint64 ExpectedPrimaryToken, uint64 ConnectionPrimaryToken, bool bConnectionClosed)
	{
		return ExpectedRecoveryGeneration == CurrentRecoveryGeneration &&
			FailedGeneration == DeliveredFailureGeneration &&
			ExpectedPrimaryToken != 0 && ExpectedPrimaryToken == ConnectionPrimaryToken &&
			!bConnectionClosed;
	}
}
