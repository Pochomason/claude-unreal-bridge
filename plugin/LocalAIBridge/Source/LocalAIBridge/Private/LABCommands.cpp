// LocalAIBridge command registry implementation.

#include "LABCommands.h"
#include "LocalAIBridge.h"

FLABRegistry& FLABRegistry::Get()
{
	// Meyers singleton: thread-safe lazy init, lives for the whole process.
	static FLABRegistry Instance;
	return Instance;
}

void FLABRegistry::Register(const FString& Action, FLABHandler Handler)
{
	if (Action.IsEmpty())
	{
		UE_LOG(LogLocalAIBridge, Warning, TEXT("FLABRegistry::Register called with empty action name; ignored."));
		return;
	}

	if (Handlers.Contains(Action))
	{
		UE_LOG(LogLocalAIBridge, Warning, TEXT("FLABRegistry: action '%s' is being re-registered; overwriting previous handler."), *Action);
	}

	Handlers.Add(Action, MoveTemp(Handler));
}

bool FLABRegistry::Dispatch(const FString& Action, const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	const FLABHandler* Found = Handlers.Find(Action);
	if (!Found || !(*Found))
	{
		OutError = FString::Printf(TEXT("Unknown action: %s"), *Action);
		OutCode = TEXT("UNKNOWN_ACTION");
		return false;
	}

	// The core guarantees OutResult is a valid MakeShared<FJsonObject>() before Dispatch.
	(*Found)(Params, OutResult, OutError, OutCode);
	return true;
}

TArray<FString> FLABRegistry::ListActions() const
{
	TArray<FString> Actions;
	Handlers.GenerateKeyArray(Actions);
	Actions.Sort();
	return Actions;
}

FLABAutoReg::FLABAutoReg(const FString& A, FLABHandler H)
{
	FLABRegistry::Get().Register(A, MoveTemp(H));
}
