// Copyright 2026 Mickie Zhou. All Rights Reserved.

using UnrealBuildTool;

public class RmtHostEditorTarget : TargetRules
{
    public RmtHostEditorTarget(TargetInfo Target) : base(Target)
    {
        Type = TargetType.Editor;
#if UE_5_9_OR_LATER
        DefaultBuildSettings = BuildSettingsVersion.V8;
        IncludeOrderVersion = EngineIncludeOrderVersion.Unreal5_9;
#else
        DefaultBuildSettings = BuildSettingsVersion.V7;
        IncludeOrderVersion = EngineIncludeOrderVersion.Unreal5_8;
#endif
        ExtraModuleNames.Add("RmtHost");
    }
}
