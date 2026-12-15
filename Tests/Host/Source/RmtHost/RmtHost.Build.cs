// Copyright 2026 Mickie Zhou. All Rights Reserved.

using UnrealBuildTool;

public class RmtHost : ModuleRules
{
    public RmtHost(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PrivateDependencyModuleNames.AddRange(new[] { "Core", "CoreUObject", "Engine", "Slate", "SlateCore", "RepMultiThreads" });
    }
}
