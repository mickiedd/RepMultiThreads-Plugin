// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

class FConfigFile;

namespace RepMultiThreads::Setup
{
	struct FReport
	{
		TArray<FText> Errors;
		TArray<FText> Warnings;
		TArray<FText> Details;

		FText ToText() const;
	};

	FReport Inspect(const FConfigFile& EngineIni);
	FReport ReadProject();
}
