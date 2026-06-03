// LocalAIBridge editor module implementation.

#include "LocalAIBridge.h"
#include "LABCommands.h"
#include "LABUtils.h"

#include "Misc/Paths.h"
#include "Misc/FileHelper.h"
#include "HAL/PlatformFileManager.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

#include <exception>

#define LOCTEXT_NAMESPACE "FLocalAIBridgeModule"

DEFINE_LOG_CATEGORY(LogLocalAIBridge);

namespace
{
	/** Build a compact response JSON string from its components. */
	FString MakeResponseJson(const FString& Id, bool bOk, const TSharedPtr<FJsonObject>& Result, const FString& Error, const FString& Code)
	{
		TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
		Root->SetStringField(TEXT("id"), Id);
		Root->SetBoolField(TEXT("ok"), bOk);

		if (bOk)
		{
			Root->SetObjectField(TEXT("result"), Result.IsValid() ? Result : MakeShared<FJsonObject>());
		}
		else
		{
			Root->SetStringField(TEXT("error"), Error);
			if (!Code.IsEmpty())
			{
				Root->SetStringField(TEXT("code"), Code);
			}
		}

		return FLABUtils::SerializeJsonObject(Root);
	}
}

void FLocalAIBridgeModule::StartupModule()
{
	// Resolve the protocol file paths once, anchored at the project directory.
	const FString ProjectDir = FLABUtils::ProjectDirAbs();
	CommandFilePath  = FPaths::Combine(ProjectDir, TEXT("antigravity_command.json"));
	ResponseFilePath = FPaths::Combine(ProjectDir, TEXT("antigravity_response.json"));
	TokenFilePath    = FPaths::Combine(ProjectDir, TEXT("Scripts"), TEXT(".bridge_token"));

	FPaths::NormalizeFilename(CommandFilePath);
	FPaths::NormalizeFilename(ResponseFilePath);
	FPaths::NormalizeFilename(TokenFilePath);

	LastServicedId.Reset();

	// Clean up any stale command left over from a previous editor run so we
	// don't immediately re-execute it.
	FLABUtils::DeleteFileIfExists(CommandFilePath);

	// Install the game-thread ticker.
	TickerHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateRaw(this, &FLocalAIBridgeModule::Tick),
		TickPeriodSeconds);

	UE_LOG(LogLocalAIBridge, Log, TEXT("LocalAIBridge started. command='%s' response='%s' token='%s' (%d actions registered)."),
		*CommandFilePath, *ResponseFilePath, *TokenFilePath, FLABRegistry::Get().ListActions().Num());
}

void FLocalAIBridgeModule::ShutdownModule()
{
	if (TickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(TickerHandle);
		TickerHandle.Reset();
	}
	UE_LOG(LogLocalAIBridge, Log, TEXT("LocalAIBridge stopped."));
}

FString FLocalAIBridgeModule::GetExpectedToken() const
{
	FString Token;
	if (FLABUtils::ReadTextFile(TokenFilePath, Token))
	{
		// Token files may contain a trailing newline.
		Token.TrimStartAndEndInline();
	}
	return Token;
}

bool FLocalAIBridgeModule::Tick(float /*DeltaTime*/)
{
	// The whole loop is defensive: a thrown exception or a bad file must never
	// take down the editor. Keep ticking regardless.
	try
	{
		IPlatformFile& PF = FPlatformFileManager::Get().GetPlatformFile();
		if (!PF.FileExists(*CommandFilePath))
		{
			return true;
		}

		FString Raw;
		if (!FLABUtils::ReadTextFile(CommandFilePath, Raw) || Raw.IsEmpty())
		{
			// File may still be mid-write; try again next tick.
			return true;
		}

		FString ParseError;
		TSharedPtr<FJsonObject> CommandObj = FLABUtils::ParseJsonObject(Raw, ParseError);
		if (!CommandObj.IsValid())
		{
			// Could be a partial write; give it one more tick before discarding.
			// To avoid spinning forever on genuinely corrupt input, emit an
			// error response and delete the command.
			UE_LOG(LogLocalAIBridge, Warning, TEXT("Failed to parse command JSON: %s"), *ParseError);

			// We could not parse the command, so we have no id to echo back.
			const FString Resp = MakeResponseJson(FString(), false, nullptr, FString::Printf(TEXT("Bad command JSON: %s"), *ParseError), TEXT("BAD_JSON"));
			FLABUtils::WriteTextFile(ResponseFilePath, Resp);
			FLABUtils::DeleteFileIfExists(CommandFilePath);
			return true;
		}

		FString Id;
		CommandObj->TryGetStringField(TEXT("id"), Id);

		// De-dupe: never run the same id twice.
		if (!Id.IsEmpty() && Id == LastServicedId)
		{
			// Stale command for an id we already answered; clean it up.
			FLABUtils::DeleteFileIfExists(CommandFilePath);
			return true;
		}

		const FString Response = HandleCommand(CommandObj);

		// Write response, then remove the command so the python side advances.
		FLABUtils::WriteTextFile(ResponseFilePath, Response);
		FLABUtils::DeleteFileIfExists(CommandFilePath);

		if (!Id.IsEmpty())
		{
			LastServicedId = Id;
		}
	}
	catch (const std::exception& Ex)
	{
		UE_LOG(LogLocalAIBridge, Error, TEXT("LocalAIBridge Tick caught std::exception: %hs"), Ex.what());
		// Try to clear the offending command so we don't loop on it.
		FLABUtils::DeleteFileIfExists(CommandFilePath);
	}
	catch (...)
	{
		UE_LOG(LogLocalAIBridge, Error, TEXT("LocalAIBridge Tick caught unknown exception."));
		FLABUtils::DeleteFileIfExists(CommandFilePath);
	}

	return true;
}

FString FLocalAIBridgeModule::HandleCommand(const TSharedPtr<FJsonObject>& CommandObj)
{
	FString Id;
	CommandObj->TryGetStringField(TEXT("id"), Id);

	FString Action;
	CommandObj->TryGetStringField(TEXT("action"), Action);

	// "params" is optional; default to an empty object so handlers never see null.
	TSharedPtr<FJsonObject> Params;
	{
		const TSharedPtr<FJsonObject>* ParamsPtr = nullptr;
		if (CommandObj->TryGetObjectField(TEXT("params"), ParamsPtr) && ParamsPtr && (*ParamsPtr).IsValid())
		{
			Params = *ParamsPtr;
		}
		else
		{
			Params = MakeShared<FJsonObject>();
		}
	}

	// ---- Token validation ----
	FString Token;
	CommandObj->TryGetStringField(TEXT("token"), Token);
	Token.TrimStartAndEndInline();

	const FString Expected = GetExpectedToken();
	if (Expected.IsEmpty())
	{
		UE_LOG(LogLocalAIBridge, Error, TEXT("No bridge token available at '%s'; rejecting command '%s'."), *TokenFilePath, *Action);
		return MakeResponseJson(Id, false, nullptr, TEXT("Server token not configured (Scripts/.bridge_token missing or empty)."), TEXT("NO_TOKEN"));
	}

	if (Token != Expected)
	{
		UE_LOG(LogLocalAIBridge, Warning, TEXT("Rejected command '%s' (id=%s): bad token."), *Action, *Id);
		return MakeResponseJson(Id, false, nullptr, TEXT("Invalid or missing token."), TEXT("BAD_TOKEN"));
	}

	if (Action.IsEmpty())
	{
		return MakeResponseJson(Id, false, nullptr, TEXT("Missing 'action'."), TEXT("BAD_PARAMS"));
	}

	// ---- Dispatch ----
	// Per contract: allocate OutResult BEFORE Dispatch; handler fills it on success.
	TSharedPtr<FJsonObject> OutResult = MakeShared<FJsonObject>();
	FString OutError;
	FString OutCode;

	bool bDispatched = false;
	try
	{
		bDispatched = FLABRegistry::Get().Dispatch(Action, Params, OutResult, OutError, OutCode);
	}
	catch (const std::exception& Ex)
	{
		UE_LOG(LogLocalAIBridge, Error, TEXT("Handler '%s' threw std::exception: %hs"), *Action, Ex.what());
		return MakeResponseJson(Id, false, nullptr, FString::Printf(TEXT("Handler threw: %hs"), Ex.what()), TEXT("HANDLER_EXCEPTION"));
	}
	catch (...)
	{
		UE_LOG(LogLocalAIBridge, Error, TEXT("Handler '%s' threw unknown exception."), *Action);
		return MakeResponseJson(Id, false, nullptr, TEXT("Handler threw an unknown exception."), TEXT("HANDLER_EXCEPTION"));
	}

	if (!bDispatched)
	{
		// Unknown action: Dispatch already filled OutError/OutCode.
		return MakeResponseJson(Id, false, nullptr, OutError, OutCode);
	}

	if (!OutError.IsEmpty())
	{
		// Handler-level failure.
		return MakeResponseJson(Id, false, nullptr, OutError, OutCode);
	}

	// Success.
	return MakeResponseJson(Id, true, OutResult, FString(), FString());
}

#undef LOCTEXT_NAMESPACE

IMPLEMENT_MODULE(FLocalAIBridgeModule, LocalAIBridge)
