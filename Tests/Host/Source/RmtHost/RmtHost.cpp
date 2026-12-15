// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "CoreMinimal.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Modules/ModuleManager.h"

#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#endif

class FRmtHostModule : public FDefaultGameModuleImpl
{
public:
	virtual void StartupModule() override
	{
		FDefaultGameModuleImpl::StartupModule();
#if PLATFORM_WINDOWS
		// Reapply after the Windows launcher has initialized its own mask.
		// Sixty simultaneous game processes can take very different times to start.
		uint64 Mask = 0;
		if (FParse::Value(FCommandLine::Get(), TEXT("RmtCpuMask="), Mask) && Mask)
		{
			if (!::SetProcessAffinityMask(::GetCurrentProcess(), static_cast<DWORD_PTR>(Mask)))
			{
				UE_LOG(LogTemp, Fatal, TEXT("Unable to set RmtCpuMask=%llu"), Mask);
			}
			UE_LOG(LogTemp, Display, TEXT("RMT_CPU_MASK %llu"), Mask);
		}
#endif
	}
};

IMPLEMENT_PRIMARY_GAME_MODULE(FRmtHostModule, RmtHost, "RmtHost");
