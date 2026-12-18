// Copyright 2026 Mickie Zhou. All Rights Reserved.

using UnrealBuildTool;

public class RepMultiThreadsEditor : ModuleRules
{
    public RepMultiThreadsEditor(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PublicDependencyModuleNames.AddRange(new[] { "Core" });
        PrivateDependencyModuleNames.AddRange(new[]
        {
            "CoreUObject", "Engine", "AssetRegistry", "Slate", "SlateCore",
            "ToolMenus", "RepMultiThreads"
        });
    }
}
