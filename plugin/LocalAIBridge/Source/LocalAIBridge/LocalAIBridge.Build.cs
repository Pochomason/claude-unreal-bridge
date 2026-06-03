// LocalAIBridge editor module build rules.

using UnrealBuildTool;

public class LocalAIBridge : ModuleRules
{
	public LocalAIBridge(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		// Match the engine/contract requirements for UE 5.7.
		DefaultBuildSettings = BuildSettingsVersion.V6;
		IncludeOrderVersion = EngineIncludeOrderVersion.Unreal5_7;

		// The bridge loop wraps handler dispatch in try/catch so a misbehaving
		// handler can never crash the editor. UE disables C++ exceptions by
		// default, so enable them explicitly for this module.
		bEnableExceptions = true;

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"CoreUObject",
				"Engine",
				"UnrealEd",
				"Slate",
				"SlateCore",
				"InputCore",
				"Json",
				"JsonUtilities",
				"Projects",
				"AssetRegistry",
				"AssetTools",
				"EditorSubsystem",
				"LevelEditor",
				"EngineSettings",
				"EnhancedInput",
				"Kismet",
				"BlueprintGraph",
				"ToolMenus",
				"DeveloperSettings",
				"PythonScriptPlugin"
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				// Handlers_Python.cpp includes ILiveCodingModule.h; UBT only adds
				// that include path when the LiveCoding module is a dependency.
				"LiveCoding"
			}
		);
	}
}
