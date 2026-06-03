// LocalAIBridge "Python / scripting / file / screenshot" handlers.
//
// Registers the following actions:
//   ue_python              - run a Python snippet inside the editor and capture output.
//   livecoding_trigger     - kick a Live Coding patch (C++ hot-reload), if available.
//   ue_run_console         - run an engine console command (GEngine/GEditor Exec).
//   ue_file_read           - read a UTF-8 text file (validated inside the project dir).
//   ue_file_write          - write a UTF-8 text file (validated inside the project dir).
//   ue_viewport_screenshot - capture the active editor viewport to Saved/Screenshots.
//
// Each handler is a free function with a UNIQUE name and is wired into the registry
// with LAB_REGISTER at the bottom of this file. Handlers must NEVER throw; the core
// also wraps Dispatch in try/catch, but we keep every handler defensive anyway.

#include "LABCommands.h"
#include "LABUtils.h"
#include "LocalAIBridge.h"

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Misc/Paths.h"
#include "Misc/DateTime.h"
#include "HAL/PlatformFileManager.h"
#include "GenericPlatform/GenericPlatformFile.h"

// Python
#include "IPythonScriptPlugin.h"

// Console exec / editor
#include "Engine/Engine.h"
#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "UnrealClient.h"

// Live Coding
#include "Features/IModularFeatures.h"
#include "ILiveCodingModule.h"

// Screenshot
#include "UnrealEdGlobals.h"
#include "Editor/UnrealEdEngine.h"
#include "LevelEditorViewport.h"
#include "HighResScreenshot.h"

// ============================================================================
//  ue_python
// ============================================================================
//
// Runs a Python snippet through the PythonScriptPlugin and captures stdout/stderr
// plus the success flag. Requires the PythonScriptPlugin to be loaded (declared as
// a plugin dependency in the .uplugin).
//
// Params:  { "code": "<python source>" }    (alias accepted: "command")
// Result:  { "ok_exec": bool, "output": "<captured log>", "errors": ["..."] }
static void HandlePython(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params object.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString Code;
	if (!Params->TryGetStringField(TEXT("code"), Code))
	{
		// Accept "command" as a friendly alias.
		Params->TryGetStringField(TEXT("command"), Code);
	}

	if (Code.IsEmpty())
	{
		OutError = TEXT("Param 'code' (python source) is required and must be non-empty.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	IPythonScriptPlugin* Py = IPythonScriptPlugin::Get();
	if (Py == nullptr || !Py->IsPythonAvailable())
	{
		OutError = TEXT("Python is not available (PythonScriptPlugin not loaded or disabled).");
		OutCode = TEXT("PYTHON_UNAVAILABLE");
		return;
	}

	// Execute as a single command string and capture the log/output.
	// ExecPythonCommandEx mutates the FPythonCommandEx in place with the results.
	FPythonCommandEx Cmd;
	Cmd.Command = Code;
	Cmd.ExecutionMode = EPythonCommandExecutionMode::ExecuteStatement;
	// Capture everything Python prints so we can ship it back to the caller.
	Cmd.Flags = EPythonCommandFlags::None;

	const bool bOk = Py->ExecPythonCommandEx(Cmd);

	OutResult->SetBoolField(TEXT("ok_exec"), bOk);
	OutResult->SetStringField(TEXT("output"), Cmd.CommandResult);

	// Surface structured log captures (errors/warnings) when present.
	TArray<TSharedPtr<FJsonValue>> LogArr;
	for (const FPythonLogOutputEntry& Entry : Cmd.LogOutput)
	{
		LogArr.Add(MakeShared<FJsonValueString>(Entry.Output));
	}
	OutResult->SetArrayField(TEXT("log"), LogArr);

	// We deliberately do NOT set OutError when the Python itself fails: the dispatch
	// succeeded (we ran the snippet) and the caller inspects ok_exec/log. This keeps
	// "the bridge worked but your code raised" distinct from "the bridge could not run".
}

// ============================================================================
//  livecoding_trigger
// ============================================================================
//
// Asks the Live Coding system to compile & patch C++ changes if it is enabled.
// This is the in-editor hot-reload path (distinct from the host-side full UBT build
// driven by the python layer).
//
// Params:  {}  (none)
// Result:  { "triggered": bool, "enabled": bool, "compiling": bool, "message": "..." }
static void HandleLiveCodingTrigger(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	// ILiveCodingModule is an IModuleInterface; obtain it via the module manager
	// (the UE 5.7 header exposes no GetModularFeatureName()). Null on non-Windows
	// or when Live Coding is unavailable in this build.
	ILiveCodingModule* LCPtr = FModuleManager::LoadModulePtr<ILiveCodingModule>("LiveCoding");
	if (!LCPtr)
	{
		OutError = TEXT("Live Coding module is not available in this build.");
		OutCode = TEXT("LIVECODING_UNAVAILABLE");
		return;
	}

	ILiveCodingModule& LC = *LCPtr;

	if (LC.IsCompiling())
	{
		OutResult->SetBoolField(TEXT("triggered"), false);
		OutResult->SetBoolField(TEXT("compiling"), true);
		OutResult->SetStringField(TEXT("message"), TEXT("Live Coding is already compiling; not enqueuing another patch."));
		return;
	}

	// Fire-and-forget: returns immediately; the patch happens asynchronously.
	LC.Compile();

	OutResult->SetBoolField(TEXT("triggered"), true);
	OutResult->SetBoolField(TEXT("compiling"), true);
	OutResult->SetStringField(TEXT("message"), TEXT("Live Coding patch requested. If nothing happens, enable Live Coding (Ctrl+Alt+F11) or use ue_compile_full."));
}

// ============================================================================
//  ue_run_console
// ============================================================================
//
// Runs an engine console command. Prefers GEditor's current world (so commands that
// need a world context behave like the in-editor console), then falls back to GEngine.
//
// Params:  { "cmd": "<console command>" }    (aliases accepted: "command", "console")
// Result:  { "executed": bool, "cmd": "<echoed>" }
static void HandleRunConsole(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params object.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString Command;
	if (!Params->TryGetStringField(TEXT("cmd"), Command))
	{
		if (!Params->TryGetStringField(TEXT("command"), Command))
		{
			Params->TryGetStringField(TEXT("console"), Command);
		}
	}

	if (Command.IsEmpty())
	{
		OutError = TEXT("Param 'cmd' (console command) is required and must be non-empty.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	if (GEngine == nullptr)
	{
		OutError = TEXT("GEngine is null; cannot execute console command.");
		OutCode = TEXT("NO_ENGINE");
		return;
	}

	bool bExecuted = false;

	// Try the editor world first (best context for gameplay/console commands).
	UWorld* World = nullptr;
	if (GEditor != nullptr)
	{
		World = GEditor->GetEditorWorldContext().World();
	}
	if (World == nullptr)
	{
		World = GEngine->GetCurrentPlayWorld();
	}

	bExecuted = GEngine->Exec(World, *Command);

	OutResult->SetBoolField(TEXT("executed"), bExecuted);
	OutResult->SetStringField(TEXT("cmd"), Command);
}

// ============================================================================
//  ue_file_read
// ============================================================================
//
// Reads a UTF-8 text file. The path is validated to live inside the project dir.
//
// Params:  { "path": "<relative-or-absolute path inside project>" }
// Result:  { "path": "<resolved abs path>", "content": "<file text>", "bytes": <int> }
static void HandleFileRead(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params object.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString InPath;
	if (!Params->TryGetStringField(TEXT("path"), InPath) || InPath.IsEmpty())
	{
		OutError = TEXT("Param 'path' is required and must be non-empty.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString AbsPath;
	FString ResolveErr;
	if (!FLABUtils::ResolveInsideProject(InPath, AbsPath, ResolveErr))
	{
		OutError = ResolveErr;
		OutCode = TEXT("PATH_OUTSIDE_PROJECT");
		return;
	}

	IPlatformFile& PF = FPlatformFileManager::Get().GetPlatformFile();
	if (!PF.FileExists(*AbsPath))
	{
		OutError = FString::Printf(TEXT("File does not exist: '%s'."), *AbsPath);
		OutCode = TEXT("NOT_FOUND");
		return;
	}

	FString Contents;
	if (!FLABUtils::ReadTextFile(AbsPath, Contents))
	{
		OutError = FString::Printf(TEXT("Failed to read file: '%s'."), *AbsPath);
		OutCode = TEXT("READ_FAILED");
		return;
	}

	OutResult->SetStringField(TEXT("path"), AbsPath);
	OutResult->SetStringField(TEXT("content"), Contents);
	OutResult->SetNumberField(TEXT("bytes"), static_cast<double>(Contents.Len()));
}

// ============================================================================
//  ue_file_write
// ============================================================================
//
// Writes a UTF-8 text file (atomic-ish via LABUtils). The path is validated to live
// inside the project dir. Parent directories are created as needed.
//
// Params:  { "path": "<relative-or-absolute path inside project>", "content": "<text>" }
// Result:  { "path": "<resolved abs path>", "bytes": <int>, "written": true }
static void HandleFileWrite(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params object.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString InPath;
	if (!Params->TryGetStringField(TEXT("path"), InPath) || InPath.IsEmpty())
	{
		OutError = TEXT("Param 'path' is required and must be non-empty.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	// "content" may legitimately be an empty string (truncate/create), so we only
	// require the field to be present, not non-empty.
	FString Content;
	if (!Params->TryGetStringField(TEXT("content"), Content))
	{
		OutError = TEXT("Param 'content' is required (may be an empty string).");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString AbsPath;
	FString ResolveErr;
	if (!FLABUtils::ResolveInsideProject(InPath, AbsPath, ResolveErr))
	{
		OutError = ResolveErr;
		OutCode = TEXT("PATH_OUTSIDE_PROJECT");
		return;
	}

	// Guardrail: refuse to clobber the .uproject or anything under Config/, matching
	// the project-wide "do not touch Config/ or the .uproject" rule.
	const FString ProjectDir = FLABUtils::ProjectDirAbs();
	const FString ConfigPrefix = ProjectDir / TEXT("Config/");
	if (AbsPath.EndsWith(TEXT(".uproject")) ||
		AbsPath.StartsWith(ConfigPrefix, ESearchCase::IgnoreCase))
	{
		OutError = FString::Printf(TEXT("Refusing to write protected path (.uproject / Config): '%s'."), *AbsPath);
		OutCode = TEXT("PROTECTED_PATH");
		return;
	}

	if (!FLABUtils::WriteTextFile(AbsPath, Content))
	{
		OutError = FString::Printf(TEXT("Failed to write file: '%s'."), *AbsPath);
		OutCode = TEXT("WRITE_FAILED");
		return;
	}

	OutResult->SetStringField(TEXT("path"), AbsPath);
	OutResult->SetNumberField(TEXT("bytes"), static_cast<double>(Content.Len()));
	OutResult->SetBoolField(TEXT("written"), true);
}

// ============================================================================
//  ue_viewport_screenshot
// ============================================================================
//
// Captures the active editor viewport to <ProjectDir>/Saved/Screenshots and returns
// the resolved absolute path. If a "path" is given it is validated inside the project;
// otherwise a timestamped filename is generated.
//
// Params:  { "path": "<optional relative-or-absolute path inside project>" }
// Result:  { "path": "<resolved abs path>", "requested": true }
static void HandleViewportScreenshot(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	// Resolve the destination path.
	FString AbsPath;

	FString InPath;
	const bool bHasPath = Params.IsValid() && Params->TryGetStringField(TEXT("path"), InPath) && !InPath.IsEmpty();

	if (bHasPath)
	{
		FString ResolveErr;
		if (!FLABUtils::ResolveInsideProject(InPath, AbsPath, ResolveErr))
		{
			OutError = ResolveErr;
			OutCode = TEXT("PATH_OUTSIDE_PROJECT");
			return;
		}
		// Ensure a .png extension so the high-res screenshot writer is happy.
		if (!AbsPath.EndsWith(TEXT(".png"), ESearchCase::IgnoreCase))
		{
			AbsPath += TEXT(".png");
		}
	}
	else
	{
		const FString Dir = FLABUtils::ProjectDirAbs() / TEXT("Saved") / TEXT("Screenshots");
		const FString FileName = FString::Printf(TEXT("LAB_%s.png"), *FDateTime::Now().ToString(TEXT("%Y%m%d_%H%M%S")));
		AbsPath = Dir / FileName;
	}

	// Make sure the destination directory exists.
	{
		IPlatformFile& PF = FPlatformFileManager::Get().GetPlatformFile();
		const FString Dir = FPaths::GetPath(AbsPath);
		if (!Dir.IsEmpty() && !PF.DirectoryExists(*Dir))
		{
			PF.CreateDirectoryTree(*Dir);
		}
	}

	// Find the active editor viewport client / its FViewport.
	FViewport* TargetViewport = nullptr;

	if (GEditor != nullptr)
	{
		// Prefer the viewport that currently has focus / is the active level viewport.
		if (FViewport* ActiveVP = GEditor->GetActiveViewport())
		{
			TargetViewport = ActiveVP;
		}
	}

	if (TargetViewport == nullptr && GEngine != nullptr)
	{
		// Fall back to the game viewport (e.g. when in PIE).
		if (GEngine->GameViewport != nullptr)
		{
			TargetViewport = GEngine->GameViewport->Viewport;
		}
	}

	if (TargetViewport == nullptr)
	{
		OutError = TEXT("No active editor/game viewport available to capture.");
		OutCode = TEXT("NO_VIEWPORT");
		return;
	}

	// Drive the high-res screenshot system to write straight to our file.
	// Setting the filename overrides the default Saved/Screenshots auto-naming.
	GetHighResScreenshotConfig().FilenameOverride = AbsPath;
	GetHighResScreenshotConfig().SetResolution(TargetViewport->GetSizeXY().X, TargetViewport->GetSizeXY().Y, 1.0f);

	// Request the capture; the file is produced on the next render frame (async).
	TargetViewport->TakeHighResScreenShot();

	OutResult->SetStringField(TEXT("path"), AbsPath);
	OutResult->SetBoolField(TEXT("requested"), true);
	// Note: capture is asynchronous (written on the next rendered frame). The caller
	// should poll for the file's existence if it needs to read the bytes immediately.
	OutResult->SetStringField(TEXT("note"), TEXT("Screenshot is written asynchronously on the next rendered frame; poll for the file."));
}

// ============================================================================
//  Registration
// ============================================================================

LAB_REGISTER("ue_python", HandlePython)
LAB_REGISTER("livecoding_trigger", HandleLiveCodingTrigger)
LAB_REGISTER("ue_run_console", HandleRunConsole)
LAB_REGISTER("ue_file_read", HandleFileRead)
LAB_REGISTER("ue_file_write", HandleFileWrite)
LAB_REGISTER("ue_viewport_screenshot", HandleViewportScreenshot)
