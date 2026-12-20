// Copyright 2026 Mickie Zhou. All Rights Reserved.

using UnrealBuildTool;
using System.IO;

public class RepMultiThreads : ModuleRules
{
    public RepMultiThreads(ReadOnlyTargetRules Target) : base(Target)
    {
        // Avoid mapping a shared editor PCH into every MSVC process during Fab builds.
        PCHUsage = Target.Platform == UnrealTargetPlatform.Win64
            ? PCHUsageMode.NoPCHs : PCHUsageMode.UseExplicitOrSharedPCHs;
        PublicDependencyModuleNames.AddRange(new[]
        {
            "Core", "CoreUObject", "Engine", "NetCore", "Sockets", "Networking", "OnlineSubsystemUtils"
        });
        PrivateDependencyModuleNames.AddRange(new[] { "PacketHandler", "EngineSettings" });

        // FSocket lacks portable options for IPv6-only mode and exclusive binding.
        if (Target.Platform == UnrealTargetPlatform.Win64 ||
            Target.Platform == UnrealTargetPlatform.Linux || Target.Platform == UnrealTargetPlatform.Mac)
        {
            PrivateIncludePaths.Add(Path.Combine(EngineDirectory, "Source/Runtime/Sockets/Private"));
        }
        if (Target.Platform == UnrealTargetPlatform.Win64)
        {
            PublicSystemLibraries.AddRange(new[] { "ws2_32.lib", "iphlpapi.lib" });
        }
    }
}
