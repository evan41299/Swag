using UnrealBuildTool;

// Pure language: lexer, compiler, VM. Depends on Core only - no UObjects, no Engine.
public class SwagScriptCore : ModuleRules
{
	public SwagScriptCore(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PublicDependencyModuleNames.Add("Core");
	}
}
