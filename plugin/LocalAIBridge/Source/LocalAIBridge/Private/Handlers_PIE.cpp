// LocalAIBridge PIE (Play-In-Editor) action handlers.
//
// Implements and registers:
//   ue_pie_start        - request a PIE session in the active viewport
//   ue_pie_stop         - request the running PIE session to end
//   ue_pie_is_active    - report whether a PIE world is currently running
//   ue_pie_send_key     - inject a keyboard key down/up into the running PIE
//   ue_pie_send_action  - inject an Enhanced Input action value into the local player
//   ue_pie_player_state - read the local player pawn's transform (+ health if present)
//
// All handlers follow the FLABHandler contract from LABCommands.h:
//   - On success: fill OutResult, leave OutError empty.
//   - On failure: set OutError (+ OutCode), do not touch OutResult.
//
// IMPORTANT: every handler must run on the game thread (the bridge ticker already
// guarantees this) and must never throw past the core try/catch.

#include "LABCommands.h"
#include "LABUtils.h"
#include "LocalAIBridge.h"

#include "Editor.h"
#include "Editor/EditorEngine.h"

#include "LevelEditor.h"
#include "IAssetViewport.h"

#include "Engine/World.h"
#include "Engine/GameViewportClient.h"
#include "Engine/LocalPlayer.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerState.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/Actor.h"

#include "Framework/Application/SlateApplication.h"
#include "InputCoreTypes.h"

#include "EnhancedInputSubsystems.h"
#include "EnhancedInputSubsystemInterface.h"
#include "InputAction.h"

#include "UObject/UObjectIterator.h"
#include "UObject/Class.h"
#include "UObject/UnrealType.h"
#include "UObject/Field.h"

// ---------------------------------------------------------------------------
// Local helpers
// ---------------------------------------------------------------------------
namespace
{
	/** The currently running PIE world (game world), or nullptr if PIE is not active. */
	UWorld* GetPIEWorld()
	{
		if (!GEditor)
		{
			return nullptr;
		}
		// PlayWorld is the live PIE world; null when not playing.
		return GEditor->PlayWorld;
	}

	/** Returns true if a PIE session is currently running. */
	bool IsPIEActive()
	{
		return GetPIEWorld() != nullptr;
	}

	/**
	 * Best-effort fetch of the local PlayerController for the running PIE session.
	 * Returns nullptr if PIE is not active or no local PC exists yet.
	 */
	APlayerController* GetPIEPlayerController()
	{
		UWorld* World = GetPIEWorld();
		if (!World)
		{
			return nullptr;
		}

		// Prefer the first *local* player controller (the one that owns input).
		for (FConstPlayerControllerIterator It = World->GetPlayerControllerIterator(); It; ++It)
		{
			if (APlayerController* PC = It->Get())
			{
				if (PC->IsLocalController())
				{
					return PC;
				}
			}
		}

		// Fallback: GameInstance's first local player controller.
		if (UGameInstance* GI = World->GetGameInstance())
		{
			if (APlayerController* PC = GI->GetFirstLocalPlayerController(World))
			{
				return PC;
			}
		}

		return nullptr;
	}

	/**
	 * Resolve an FKey from a JSON-supplied key name. Tries the engine's key
	 * registry first (covers "SpaceBar", "LeftMouseButton", "Gamepad_FaceButton_Bottom",
	 * etc.), then falls back to treating a single character as a literal key.
	 * Returns true on success.
	 */
	bool ResolveKey(const FString& KeyName, FKey& OutKey)
	{
		if (KeyName.IsEmpty())
		{
			return false;
		}

		// Direct lookup against the registered key table.
		FKey Candidate(*KeyName);
		if (Candidate.IsValid())
		{
			OutKey = Candidate;
			return true;
		}

		// Single-character convenience: "a", "W", "1" -> the matching key.
		if (KeyName.Len() == 1)
		{
			const TCHAR C = FChar::ToUpper(KeyName[0]);
			FKey CharKey(*FString::Chr(C));
			if (CharKey.IsValid())
			{
				OutKey = CharKey;
				return true;
			}
		}

		return false;
	}

	/**
	 * Try to read a numeric "health"-like property off an actor via reflection.
	 * Looks for common names: Health, CurrentHealth, HP. Returns true if found.
	 */
	bool TryReadHealth(AActor* Actor, double& OutHealth, FString& OutFoundName)
	{
		if (!Actor)
		{
			return false;
		}

		UClass* Cls = Actor->GetClass();
		static const TCHAR* Candidates[] = { TEXT("Health"), TEXT("CurrentHealth"), TEXT("HP"), TEXT("Hp") };

		for (const TCHAR* Name : Candidates)
		{
			FProperty* Prop = Cls->FindPropertyByName(FName(Name));
			if (!Prop)
			{
				continue;
			}

			const void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(Actor);

			if (const FFloatProperty* FloatProp = CastField<FFloatProperty>(Prop))
			{
				OutHealth = static_cast<double>(FloatProp->GetPropertyValue(ValuePtr));
				OutFoundName = Name;
				return true;
			}
			if (const FDoubleProperty* DoubleProp = CastField<FDoubleProperty>(Prop))
			{
				OutHealth = DoubleProp->GetPropertyValue(ValuePtr);
				OutFoundName = Name;
				return true;
			}
			if (const FIntProperty* IntProp = CastField<FIntProperty>(Prop))
			{
				OutHealth = static_cast<double>(IntProp->GetPropertyValue(ValuePtr));
				OutFoundName = Name;
				return true;
			}
		}

		return false;
	}

	/**
	 * Locate a UInputAction asset by a JSON-supplied name or object path.
	 * Accepts either a full object path ("/Game/Input/IA_Jump.IA_Jump") or a
	 * plain asset name ("IA_Jump"), matched against loaded InputAction objects.
	 */
	UInputAction* ResolveInputAction(const FString& ActionName)
	{
		if (ActionName.IsEmpty())
		{
			return nullptr;
		}

		// 1) Try as a direct object/asset path.
		if (UInputAction* Direct = LoadObject<UInputAction>(nullptr, *ActionName))
		{
			return Direct;
		}

		// 2) Scan already-loaded InputAction objects for a name match.
		for (TObjectIterator<UInputAction> It; It; ++It)
		{
			UInputAction* IA = *It;
			if (!IsValid(IA))
			{
				continue;
			}
			if (IA->GetName().Equals(ActionName, ESearchCase::IgnoreCase) ||
				IA->GetPathName().Equals(ActionName, ESearchCase::IgnoreCase))
			{
				return IA;
			}
		}

		return nullptr;
	}
}

// ---------------------------------------------------------------------------
// ue_pie_start
// ---------------------------------------------------------------------------
static void HandlePieStart(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	if (!GEditor)
	{
		OutError = TEXT("GEditor is not available.");
		OutCode = TEXT("NO_EDITOR");
		return;
	}

	if (IsPIEActive())
	{
		// Already playing: treat as idempotent success.
		OutResult->SetBoolField(TEXT("started"), false);
		OutResult->SetBoolField(TEXT("already_active"), true);
		OutResult->SetStringField(TEXT("note"), TEXT("PIE session already running."));
		return;
	}

	// Configure a play-in-active-viewport session.
	FRequestPlaySessionParams SessionParams;
	SessionParams.SessionDestination = EPlaySessionDestinationType::InProcess;
	SessionParams.WorldType = EPlaySessionWorldType::PlayInEditor;

	// Reproducir DENTRO del viewport activo del editor (no en ventana flotante):
	// así ue_viewport_screenshot captura la VISTA DE JUEGO y se puede verificar
	// visualmente. Sin DestinationSlateViewport, InProcess abre una ventana aparte
	// que el bridge no puede capturar.
	{
		FLevelEditorModule& LevelEditorModule =
			FModuleManager::GetModuleChecked<FLevelEditorModule>(TEXT("LevelEditor"));
		TSharedPtr<class IAssetViewport> ActiveViewport = LevelEditorModule.GetFirstActiveViewport();
		if (ActiveViewport.IsValid())
		{
			SessionParams.DestinationSlateViewport = ActiveViewport;
		}
	}

	// Sólo ENCOLAR la petición. NO llamar StartQueuedPlaySessionRequest() aquí:
	// arranca PIE de forma SÍNCRONA (duplica world, carga assets, compila BP) y
	// bloquea el game thread cientos de ms dentro del Tick del bridge -> la
	// respuesta no se escribe y el cliente agota timeout (el "cuelgue"). El editor
	// arranca la cola por sí mismo en su próximo tick de motor, sin bloquear.
	GEditor->RequestPlaySession(SessionParams);

	OutResult->SetBoolField(TEXT("started"), true);
	OutResult->SetBoolField(TEXT("already_active"), false);
	OutResult->SetBoolField(TEXT("queued"), true);
	OutResult->SetStringField(TEXT("note"), TEXT("PIE encolado (no-bloqueante); activo en ~1 tick del editor. Sondear ue_pie_is_active."));
}
LAB_REGISTER("ue_pie_start", HandlePieStart)

// ---------------------------------------------------------------------------
// ue_pie_stop
// ---------------------------------------------------------------------------
static void HandlePieStop(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	if (!GEditor)
	{
		OutError = TEXT("GEditor is not available.");
		OutCode = TEXT("NO_EDITOR");
		return;
	}

	const bool bWasActive = IsPIEActive();

	if (bWasActive)
	{
		GEditor->RequestEndPlayMap();
	}

	OutResult->SetBoolField(TEXT("stopped"), bWasActive);
	OutResult->SetBoolField(TEXT("was_active"), bWasActive);
	if (!bWasActive)
	{
		OutResult->SetStringField(TEXT("note"), TEXT("No PIE session was running."));
	}
}
LAB_REGISTER("ue_pie_stop", HandlePieStop)

// ---------------------------------------------------------------------------
// ue_pie_is_active
// ---------------------------------------------------------------------------
static void HandlePieIsActive(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	const bool bActive = IsPIEActive();
	OutResult->SetBoolField(TEXT("active"), bActive);

	if (bActive)
	{
		if (UWorld* World = GetPIEWorld())
		{
			OutResult->SetNumberField(TEXT("time_seconds"), World->GetTimeSeconds());
			OutResult->SetBoolField(TEXT("paused"), World->IsPaused());
		}
	}
}
LAB_REGISTER("ue_pie_is_active", HandlePieIsActive)

// ---------------------------------------------------------------------------
// ue_pie_send_key
//   params: { "key": "<name>", "pressed": true|false }
// ---------------------------------------------------------------------------
static void HandlePieSendKey(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	if (!IsPIEActive())
	{
		OutError = TEXT("No PIE session is running.");
		OutCode = TEXT("NO_PIE");
		return;
	}

	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params; expected { key, pressed }.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString KeyName;
	if (!Params->TryGetStringField(TEXT("key"), KeyName) || KeyName.IsEmpty())
	{
		OutError = TEXT("Missing required string param 'key'.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	bool bPressed = true;
	Params->TryGetBoolField(TEXT("pressed"), bPressed); // optional, defaults to true

	FKey Key;
	if (!ResolveKey(KeyName, Key))
	{
		OutError = FString::Printf(TEXT("Unknown key '%s'."), *KeyName);
		OutCode = TEXT("BAD_KEY");
		return;
	}

	if (!FSlateApplication::IsInitialized())
	{
		OutError = TEXT("Slate application is not initialized.");
		OutCode = TEXT("NO_SLATE");
		return;
	}

	FSlateApplication& App = FSlateApplication::Get();

	// Primary path: inject a synthetic Slate key event. PIE input is routed
	// through Slate, so a key down/up here reaches the PlayerController.
	bool bDelivered = false;
	FString Method = TEXT("slate");

	// We need a character code for printable keys (best effort).
	const uint32* CharCodePtr = nullptr;
	const uint32* KeyCodePtr = nullptr;
	uint32 CharCode = 0;
	uint32 KeyCode = 0;
	FInputKeyManager::Get().GetCodesFromKey(Key, KeyCodePtr, CharCodePtr);
	if (KeyCodePtr) { KeyCode = *KeyCodePtr; }
	if (CharCodePtr) { CharCode = *CharCodePtr; }

	const bool bIsRepeat = false;
	FKeyEvent KeyEvent(
		Key,
		FModifierKeysState(),
		FSlateApplication::Get().GetUserIndexForKeyboard(),
		bIsRepeat,
		CharCode,
		KeyCode);

	if (bPressed)
	{
		bDelivered = App.ProcessKeyDownEvent(KeyEvent);
		// For printable characters, also surface a char event so text input works.
		if (CharCode != 0)
		{
			FCharacterEvent CharEvent(
				static_cast<TCHAR>(CharCode),
				FModifierKeysState(),
				FSlateApplication::Get().GetUserIndexForKeyboard(),
				bIsRepeat);
			App.ProcessKeyCharEvent(CharEvent);
		}
	}
	else
	{
		bDelivered = App.ProcessKeyUpEvent(KeyEvent);
	}

	// Fallback path: if Slate did not handle the event (e.g. viewport not focused),
	// push the key state straight onto the PlayerController's input stack.
	if (!bDelivered)
	{
		if (APlayerController* PC = GetPIEPlayerController())
		{
			// FInputKeyParams is UE_DEPRECATED(5.6). Use the non-deprecated
			// FInputKeyEventArgs constructor that takes an FInputDeviceId + timestamp
			// (the 4-arg device-id overload is itself deprecated in 5.6).
			const EInputEvent EventType = bPressed ? EInputEvent::IE_Pressed : EInputEvent::IE_Released;
			FInputKeyEventArgs KeyArgs(
				/*InViewport*/ nullptr,
				/*InInputDevice*/ FInputDeviceId::CreateFromInternalId(0),
				/*InKey*/ Key,
				/*InEvent*/ EventType,
				/*InEventTimestamp*/ FPlatformTime::Cycles64());
			KeyArgs.AmountDepressed = bPressed ? 1.0f : 0.0f;
			PC->InputKey(KeyArgs);
			bDelivered = true;
			Method = TEXT("player_controller");
		}
	}

	OutResult->SetStringField(TEXT("key"), Key.ToString());
	OutResult->SetBoolField(TEXT("pressed"), bPressed);
	OutResult->SetBoolField(TEXT("delivered"), bDelivered);
	OutResult->SetStringField(TEXT("method"), Method);
}
LAB_REGISTER("ue_pie_send_key", HandlePieSendKey)

// ---------------------------------------------------------------------------
// ue_pie_send_action
//   params: { "action": "<IA name or path>", "value": <float> }
//   Uses Enhanced Input injection on the local player's
//   UEnhancedInputLocalPlayerSubsystem.
// ---------------------------------------------------------------------------
static void HandlePieSendAction(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	if (!IsPIEActive())
	{
		OutError = TEXT("No PIE session is running.");
		OutCode = TEXT("NO_PIE");
		return;
	}

	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params; expected { action, value }.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString ActionName;
	if (!Params->TryGetStringField(TEXT("action"), ActionName) || ActionName.IsEmpty())
	{
		OutError = TEXT("Missing required string param 'action'.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	double Value = 1.0;
	Params->TryGetNumberField(TEXT("value"), Value); // optional, defaults to 1.0

	APlayerController* PC = GetPIEPlayerController();
	if (!PC)
	{
		OutError = TEXT("No local PlayerController in the running PIE session.");
		OutCode = TEXT("NO_PC");
		return;
	}

	ULocalPlayer* LP = PC->GetLocalPlayer();
	if (!LP)
	{
		OutError = TEXT("PlayerController has no LocalPlayer.");
		OutCode = TEXT("NO_LOCAL_PLAYER");
		return;
	}

	UEnhancedInputLocalPlayerSubsystem* Subsystem =
		LP->GetSubsystem<UEnhancedInputLocalPlayerSubsystem>();
	if (!Subsystem)
	{
		OutError = TEXT("UEnhancedInputLocalPlayerSubsystem not found; project may not use Enhanced Input.");
		OutCode = TEXT("NO_ENHANCED_INPUT");
		return;
	}

	UInputAction* InputAction = ResolveInputAction(ActionName);
	if (!InputAction)
	{
		OutError = FString::Printf(TEXT("InputAction '%s' not found (try full asset path)."), *ActionName);
		OutCode = TEXT("NO_ACTION");
		return;
	}

	// Build an input value matching the action's value type so axis/2D actions work.
	FInputActionValue InjectValue;
	switch (InputAction->ValueType)
	{
	case EInputActionValueType::Boolean:
		InjectValue = FInputActionValue(Value != 0.0);
		break;
	case EInputActionValueType::Axis1D:
		InjectValue = FInputActionValue(static_cast<float>(Value));
		break;
	case EInputActionValueType::Axis2D:
		InjectValue = FInputActionValue(FVector2D(static_cast<float>(Value), static_cast<float>(Value)));
		break;
	case EInputActionValueType::Axis3D:
		InjectValue = FInputActionValue(FVector(static_cast<float>(Value)));
		break;
	default:
		InjectValue = FInputActionValue(static_cast<float>(Value));
		break;
	}

	// No additional modifiers/triggers: inject the raw value for this frame.
	Subsystem->InjectInputForAction(InputAction, InjectValue, /*Modifiers*/ {}, /*Triggers*/ {});

	OutResult->SetStringField(TEXT("action"), InputAction->GetName());
	OutResult->SetStringField(TEXT("action_path"), InputAction->GetPathName());
	OutResult->SetNumberField(TEXT("value"), Value);
	OutResult->SetBoolField(TEXT("injected"), true);
	OutResult->SetStringField(TEXT("note"),
		TEXT("Injected for one frame via Enhanced Input; call repeatedly for held actions."));
}
LAB_REGISTER("ue_pie_send_action", HandlePieSendAction)

// ---------------------------------------------------------------------------
// ue_pie_player_state
//   Returns the local player pawn's location/rotation, plus health if a
//   Health-like property is found by reflection.
// ---------------------------------------------------------------------------
static void HandlePiePlayerState(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	if (!IsPIEActive())
	{
		OutError = TEXT("No PIE session is running.");
		OutCode = TEXT("NO_PIE");
		return;
	}

	APlayerController* PC = GetPIEPlayerController();
	if (!PC)
	{
		OutError = TEXT("No local PlayerController in the running PIE session.");
		OutCode = TEXT("NO_PC");
		return;
	}

	OutResult->SetBoolField(TEXT("has_controller"), true);

	APawn* Pawn = PC->GetPawn();
	if (!Pawn)
	{
		// Controller exists but is not possessing a pawn (spectator / pre-spawn).
		OutResult->SetBoolField(TEXT("has_pawn"), false);
		OutResult->SetStringField(TEXT("note"), TEXT("PlayerController is not possessing a pawn."));

		// Still report control rotation for camera-only states.
		const FRotator ControlRot = PC->GetControlRotation();
		OutResult->SetArrayField(TEXT("control_rotation"),
			FLABUtils::JsonFromRotator(ControlRot));
		return;
	}

	OutResult->SetBoolField(TEXT("has_pawn"), true);
	OutResult->SetStringField(TEXT("pawn_name"), Pawn->GetName());
	OutResult->SetStringField(TEXT("pawn_class"), Pawn->GetClass()->GetName());

	const FVector Location = Pawn->GetActorLocation();
	const FRotator Rotation = Pawn->GetActorRotation();
	const FVector Velocity = Pawn->GetVelocity();

	OutResult->SetArrayField(TEXT("location"), FLABUtils::JsonFromVector(Location));
	OutResult->SetArrayField(TEXT("rotation"), FLABUtils::JsonFromRotator(Rotation));
	OutResult->SetArrayField(TEXT("velocity"), FLABUtils::JsonFromVector(Velocity));
	OutResult->SetNumberField(TEXT("speed"), Velocity.Size());

	const FRotator ControlRot = PC->GetControlRotation();
	OutResult->SetArrayField(TEXT("control_rotation"), FLABUtils::JsonFromRotator(ControlRot));

	// Health via reflection: try the pawn first, then the controller, then the PlayerState.
	double Health = 0.0;
	FString FoundName;
	if (TryReadHealth(Pawn, Health, FoundName) ||
		TryReadHealth(PC, Health, FoundName) ||
		TryReadHealth(PC->PlayerState.Get(), Health, FoundName))
	{
		OutResult->SetNumberField(TEXT("health"), Health);
		OutResult->SetStringField(TEXT("health_property"), FoundName);
	}
	else
	{
		OutResult->SetBoolField(TEXT("health_found"), false);
	}
}
LAB_REGISTER("ue_pie_player_state", HandlePiePlayerState)
