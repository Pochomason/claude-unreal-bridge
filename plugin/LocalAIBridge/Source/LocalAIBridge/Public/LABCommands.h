// LocalAIBridge command registry contract.
//
// This header defines the EXACT registration contract that every handler .cpp
// (#include "LABCommands.h") relies on. Do not change signatures without
// updating all handlers.

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Templates/Function.h"

/**
 * Handler signature used by every LocalAIBridge action handler.
 *
 * Params    : parsed "params" object from the incoming command JSON (may be valid-but-empty).
 * OutResult : pre-allocated (MakeShared) result object the handler fills on success.
 * OutError  : on failure, set a human-readable error message (leave empty on success).
 * OutCode   : on failure, set a short machine code (e.g. TEXT("BAD_PARAMS")).
 *
 * Contract:
 *  - The core allocates OutResult = MakeShared<FJsonObject>() BEFORE Dispatch.
 *  - On success: fill OutResult, leave OutError empty.
 *  - On failure: set OutError (+ optional OutCode), do NOT touch OutResult.
 */
typedef TFunction<void(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)> FLABHandler;

/**
 * Process-wide registry of action handlers. Meyers singleton.
 */
class LOCALAIBRIDGE_API FLABRegistry
{
public:
	/** Access the single global registry instance. */
	static FLABRegistry& Get();

	/** Register (or overwrite) the handler for a given action name. */
	void Register(const FString& Action, FLABHandler Handler);

	/**
	 * Dispatch an action.
	 * @return true if the action existed and was invoked (check OutError for handler-level failure);
	 *         false if the action is unknown (OutError/OutCode are set to an UNKNOWN_ACTION error).
	 */
	bool Dispatch(const FString& Action, const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode);

	/** List every registered action name. */
	TArray<FString> ListActions() const;

private:
	FLABRegistry() = default;

	TMap<FString, FLABHandler> Handlers;
};

/**
 * Auto-registration helper. Construct one static instance per handler to wire it
 * into the registry at static-init time.
 */
struct LOCALAIBRIDGE_API FLABAutoReg
{
	FLABAutoReg(const FString& A, FLABHandler H);
};

/**
 * Convenience macro: register a free function FN under action string ACTION.
 *
 * Usage (at file scope, after the handler definition):
 *   LAB_REGISTER("ue_actors_spawn", HandleActorsSpawn)
 */
#define LAB_REGISTER(ACTION, FN) static FLABAutoReg LABReg_##FN(TEXT(ACTION), FLABHandler(&FN));
