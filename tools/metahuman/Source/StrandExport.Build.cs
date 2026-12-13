using UnrealBuildTool;

public class StrandExport : ModuleRules
{
    public StrandExport(ReadOnlyTargetRules t) : base(t)
    {
        PCHUsage = PCHUsageMode.NoPCHs;
        PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "UnrealEd", "HairStrandsCore", "MeshDescription", "ImageCore", "RenderCore", "RHI" });
    }
}
