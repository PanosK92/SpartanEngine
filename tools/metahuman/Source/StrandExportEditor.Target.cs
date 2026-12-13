using UnrealBuildTool;

public class StrandExportEditorTarget : TargetRules
{
    public StrandExportEditorTarget(TargetInfo t) : base(t)
    {
        Type = TargetType.Editor;
        DefaultBuildSettings = BuildSettingsVersion.V8;
        IncludeOrderVersion = EngineIncludeOrderVersion.Unreal5_9;
        ExtraModuleNames.Add("StrandExport");
    }
}
