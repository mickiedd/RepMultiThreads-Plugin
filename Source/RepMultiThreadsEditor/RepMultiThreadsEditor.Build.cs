// Copyright 2026 Mickie Zhou. All Rights Reserved.

using UnrealBuildTool;

public class RepMultiThreadsEditor : ModuleRules
{
    public RepMultiThreadsEditor(ReadOnlyTargetRules Target) : base(Target)
    {
        // Avoid mapping a shared editor PCH into every MSVC process during Fab builds.
        PCHUsage = Target.Platform == UnrealTargetPlatform.Win64
            ? PCHUsageMode.NoPCHs : PCHUsageMode.UseExplicitOrSharedPCHs;
        PublicDependencyModuleNames.AddRange(new[] { "Core" });
        PrivateDependencyModuleNames.AddRange(new[]
        {
            "CoreUObject", "Engine", "AssetRegistry", "Slate", "SlateCore",
            "ToolMenus", "RepMultiThreads"
        });
    }
}
