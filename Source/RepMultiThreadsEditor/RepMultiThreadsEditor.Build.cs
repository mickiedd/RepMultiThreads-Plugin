// Copyright 2026 Mickie Zhou. All Rights Reserved.

using UnrealBuildTool;

public class RepMultiThreadsEditor : ModuleRules
{
    public RepMultiThreadsEditor(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PrivateDependencyModuleNames.AddRange(new[]
        {
            "Core", "CoreUObject", "Engine", "AssetRegistry", "Slate", "SlateCore",
            "ToolMenus", "RepMultiThreads"
        });
    }
}
