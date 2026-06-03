// LocalAIBridge editor module interface.

#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleManager.h"
#include "Containers/Ticker.h"

/** Log category for the whole bridge. */
DECLARE_LOG_CATEGORY_EXTERN(LogLocalAIBridge, Log, All);

/**
 * Editor module that runs the file-protocol bridge loop.
 *
 * On StartupModule it installs an FTSTicker (game thread, ~10 Hz). Each tick it:
 *   1. Looks for <ProjectDir>/antigravity_command.json.
 *   2. If present and its "id" differs from the last serviced id, parses it,
 *      validates "token" against Scripts/.bridge_token, allocates a fresh
 *      OutResult, calls FLABRegistry::Get().Dispatch(action, params, ...).
 *   3. Writes <ProjectDir>/antigravity_response.json = {id, ok, result|error, code}.
 *   4. Deletes the command file.
 *
 * Everything is wrapped in try/catch so a misbehaving handler can never crash
 * the editor.
 */
class FLocalAIBridgeModule : public IModuleInterface
{
public:
	// IModuleInterface
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

private:
	/** Per-tick driver for the file protocol. Always returns true to keep ticking. */
	bool Tick(float DeltaTime);

	/** Read the shared secret from Scripts/.bridge_token (cached). */
	FString GetExpectedToken() const;

	/** Process one parsed command JSON object and produce the response JSON string. */
	FString HandleCommand(const TSharedPtr<class FJsonObject>& CommandObj);

private:
	/** Handle for the registered ticker delegate. */
	FTSTicker::FDelegateHandle TickerHandle;

	/** Cached absolute paths (resolved once at startup). */
	FString CommandFilePath;
	FString ResponseFilePath;
	FString TokenFilePath;

	/** The id of the last command we already serviced (so we don't re-run it). */
	FString LastServicedId;

	/** Seconds between ticker invocations. */
	static constexpr float TickPeriodSeconds = 0.1f;
};
