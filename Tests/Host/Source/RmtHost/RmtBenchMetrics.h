// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

class UWorld;

/** One dedicated server, one set of connections, any number of non-overlapping windows. */
class FRmtBenchMetrics final
{
public:
	FRmtBenchMetrics() = default;
	FRmtBenchMetrics(const FRmtBenchMetrics&) = delete;
	FRmtBenchMetrics& operator=(const FRmtBenchMetrics&) = delete;

	void Install(UWorld* World);
	void Start();
	FString Finish(double& OutBeginSeconds, double& OutEndSeconds);
	static FString Header();

private:
	struct FState;
	TSharedPtr<FState> State;
};
