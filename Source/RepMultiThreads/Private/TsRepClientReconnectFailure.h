// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

namespace TsRepClientReconnectFailure
{
	inline FString BuildCommand(const bool bRouterUnreachable, const uint16 RouterPort)
	{
		if (!bRouterUnreachable)
		{
			return FString(TEXT("ClientReturnToMainMenu ReconnectFailed"));
		}
		return FString::Printf(TEXT("ClientReturnToMainMenu ReconnectFailed RouterUnreachable:port=%u"),
			static_cast<uint32>(RouterPort));
	}
}
