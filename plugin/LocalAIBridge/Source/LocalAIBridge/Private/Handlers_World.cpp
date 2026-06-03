// LocalAIBridge world / actor / asset handlers.
//
// Implements the "world" half of the bridge protocol:
//   ping, ue_actors_list, ue_actors_spawn, ue_actors_set_transform,
//   ue_actors_set_property, ue_actors_get_properties, ue_actors_delete,
//   ue_level_list, ue_level_load, ue_assets_list, ue_assets_search,
//   ue_assets_save_all, ue_class_info
//
// Every handler is a free function with a unique name and is wired into the
// registry via LAB_REGISTER at file scope. All UObject/editor work runs on the
// game thread (the bridge ticker guarantees this) and is defensive: missing or
// malformed params produce a clean OutError/OutCode rather than touching
// OutResult or crashing the editor.

#include "LABCommands.h"
#include "LABUtils.h"
#include "LocalAIBridge.h"

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "Engine/Level.h"
#include "EngineUtils.h"
#include "Engine/Selection.h"
#include "GameFramework/Actor.h"

#include "Subsystems/EditorActorSubsystem.h"
#include "Subsystems/EditorAssetSubsystem.h"
#include "LevelEditorSubsystem.h"

#include "UObject/Class.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/SoftObjectPath.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetRegistry/ARFilter.h"

#include "Modules/ModuleManager.h"
#include "Misc/PackageName.h"

// =============================================================================
// Local helpers (file-private)
// =============================================================================
namespace
{
	/** Fetch the editor actor subsystem, or null (+ filled error) if unavailable. */
	UEditorActorSubsystem* GetActorSubsystem(FString& OutError, FString& OutCode)
	{
		if (!GEditor)
		{
			OutError = TEXT("GEditor is not available.");
			OutCode = TEXT("NO_EDITOR");
			return nullptr;
		}

		UEditorActorSubsystem* Subsystem = GEditor->GetEditorSubsystem<UEditorActorSubsystem>();
		if (!Subsystem)
		{
			OutError = TEXT("EditorActorSubsystem is not available.");
			OutCode = TEXT("NO_SUBSYSTEM");
		}
		return Subsystem;
	}

	/** Fetch the editor asset subsystem, or null (+ filled error) if unavailable. */
	UEditorAssetSubsystem* GetAssetSubsystem(FString& OutError, FString& OutCode)
	{
		if (!GEditor)
		{
			OutError = TEXT("GEditor is not available.");
			OutCode = TEXT("NO_EDITOR");
			return nullptr;
		}

		UEditorAssetSubsystem* Subsystem = GEditor->GetEditorSubsystem<UEditorAssetSubsystem>();
		if (!Subsystem)
		{
			OutError = TEXT("EditorAssetSubsystem is not available.");
			OutCode = TEXT("NO_SUBSYSTEM");
		}
		return Subsystem;
	}

	/** Get the editor's current (PIE-agnostic) editor world, or null. */
	UWorld* GetEditorWorldChecked(FString& OutError, FString& OutCode)
	{
		if (!GEditor)
		{
			OutError = TEXT("GEditor is not available.");
			OutCode = TEXT("NO_EDITOR");
			return nullptr;
		}

		UWorld* World = GEditor->GetEditorWorldContext().World();
		if (!World)
		{
			OutError = TEXT("No editor world is currently loaded.");
			OutCode = TEXT("NO_WORLD");
		}
		return World;
	}

	/**
	 * Find an actor in the editor world by its label (the user-facing name shown
	 * in the editor) first, falling back to the internal object name. Returns
	 * null if no match.
	 */
	AActor* FindActorByName(UWorld* World, const FString& Name)
	{
		if (!World || Name.IsEmpty())
		{
			return nullptr;
		}

		// Pass 1: exact label match (what users normally pass).
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			AActor* Actor = *It;
			if (Actor && Actor->GetActorLabel() == Name)
			{
				return Actor;
			}
		}

		// Pass 2: internal object name match.
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			AActor* Actor = *It;
			if (Actor && Actor->GetName() == Name)
			{
				return Actor;
			}
		}

		return nullptr;
	}

	/** Build a JSON object describing an actor (label, class, transform, path). */
	TSharedPtr<FJsonObject> ActorToJson(AActor* Actor)
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		if (!Actor)
		{
			return Obj;
		}

		Obj->SetStringField(TEXT("name"), Actor->GetActorLabel());
		Obj->SetStringField(TEXT("internal_name"), Actor->GetName());
		Obj->SetStringField(TEXT("class"), Actor->GetClass() ? Actor->GetClass()->GetName() : TEXT(""));
		Obj->SetStringField(TEXT("class_path"), Actor->GetClass() ? Actor->GetClass()->GetPathName() : TEXT(""));
		Obj->SetStringField(TEXT("path"), Actor->GetPathName());

		const FTransform Xf = Actor->GetActorTransform();
		Obj->SetArrayField(TEXT("location"), FLABUtils::JsonFromVector(Xf.GetLocation()));
		Obj->SetArrayField(TEXT("rotation"), FLABUtils::JsonFromRotator(Xf.GetRotation().Rotator()));
		Obj->SetArrayField(TEXT("scale"), FLABUtils::JsonFromVector(Xf.GetScale3D()));

		return Obj;
	}

	/** Access the AssetRegistry interface. */
	IAssetRegistry& GetAssetRegistry()
	{
		FAssetRegistryModule& Module =
			FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
		return Module.Get();
	}

	/** Convert an FAssetData into a compact JSON description. */
	TSharedPtr<FJsonObject> AssetDataToJson(const FAssetData& Data)
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("name"), Data.AssetName.ToString());
		Obj->SetStringField(TEXT("class"), Data.AssetClassPath.GetAssetName().ToString());
		Obj->SetStringField(TEXT("package"), Data.PackageName.ToString());
		Obj->SetStringField(TEXT("object_path"), Data.GetObjectPathString());
		return Obj;
	}

	/**
	 * Set a single named UPROPERTY on an object from a JSON value, using string
	 * import (handles numeric / bool / enum / string / struct via ImportText).
	 * Returns false (+ error) on failure.
	 */
	bool SetPropertyFromJson(UObject* Object, const FString& PropName, const TSharedPtr<FJsonValue>& Value,
		FString& OutError, FString& OutCode)
	{
		if (!Object)
		{
			OutError = TEXT("Null object for property set.");
			OutCode = TEXT("BAD_PARAMS");
			return false;
		}

		FProperty* Prop = Object->GetClass()->FindPropertyByName(*PropName);
		if (!Prop)
		{
			OutError = FString::Printf(TEXT("Property '%s' not found on class '%s'."),
				*PropName, *Object->GetClass()->GetName());
			OutCode = TEXT("NO_PROPERTY");
			return false;
		}

		// Render the JSON value to a string ImportText can consume.
		FString ValueStr;
		switch (Value.IsValid() ? Value->Type : EJson::Null)
		{
		case EJson::String:
			ValueStr = Value->AsString();
			break;
		case EJson::Number:
			ValueStr = FString::SanitizeFloat(Value->AsNumber());
			// Integers should not carry a trailing ".0"; let ImportText coerce,
			// but prefer a clean integer rendering when the number is whole.
			if (FMath::IsNearlyEqual(Value->AsNumber(), FMath::RoundToDouble(Value->AsNumber())))
			{
				ValueStr = FString::Printf(TEXT("%lld"), static_cast<int64>(FMath::RoundToDouble(Value->AsNumber())));
			}
			break;
		case EJson::Boolean:
			ValueStr = Value->AsBool() ? TEXT("true") : TEXT("false");
			break;
		case EJson::Array:
		case EJson::Object:
		{
			// AsString() on a JSON container returns empty, which would silently
			// import a blank value. Reject explicitly and point the caller at the
			// dedicated transform tool for vector-like data.
			OutError = FString::Printf(
				TEXT("Property '%s' was given a JSON array/object; set_property only ")
				TEXT("supports scalar values. Use ue_actors_set_transform for ")
				TEXT("location/rotation/scale."),
				*PropName);
			OutCode = TEXT("BAD_PARAMS");
			return false;
		}
		default:
			OutError = FString::Printf(TEXT("Unsupported JSON value type for property '%s'."), *PropName);
			OutCode = TEXT("BAD_PARAMS");
			return false;
		}

		void* PropAddr = Prop->ContainerPtrToValuePtr<void>(Object);

#if WITH_EDITOR
		Object->PreEditChange(Prop);
#endif

		const TCHAR* Result = Prop->ImportText_Direct(*ValueStr, PropAddr, Object, PPF_None);
		if (Result == nullptr)
		{
			OutError = FString::Printf(TEXT("Failed to import value '%s' into property '%s'."),
				*ValueStr, *PropName);
			OutCode = TEXT("IMPORT_FAILED");
			return false;
		}

#if WITH_EDITOR
		FPropertyChangedEvent ChangeEvent(Prop);
		Object->PostEditChangeProperty(ChangeEvent);
#endif

		return true;
	}

	/** Export a single UPROPERTY to a JSON value (string-rendered). */
	TSharedPtr<FJsonValue> PropertyToJson(UObject* Object, FProperty* Prop)
	{
		if (!Object || !Prop)
		{
			return MakeShared<FJsonValueNull>();
		}

		const void* PropAddr = Prop->ContainerPtrToValuePtr<void>(Object);
		FString Exported;
		Prop->ExportTextItem_Direct(Exported, PropAddr, nullptr, Object, PPF_None);
		return MakeShared<FJsonValueString>(Exported);
	}
}

// =============================================================================
// ping
// =============================================================================
static void HandlePing(const TSharedPtr<FJsonObject>& /*Params*/, TSharedPtr<FJsonObject>& OutResult,
	FString& /*OutError*/, FString& /*OutCode*/)
{
	OutResult->SetBoolField(TEXT("pong"), true);
	OutResult->SetStringField(TEXT("version"), TEXT("1.0"));
}
LAB_REGISTER("ping", HandlePing)

// =============================================================================
// ue_actors_list
// =============================================================================
static void HandleActorsList(const TSharedPtr<FJsonObject>& /*Params*/, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	UWorld* World = GetEditorWorldChecked(OutError, OutCode);
	if (!World)
	{
		return;
	}

	TArray<TSharedPtr<FJsonValue>> Actors;
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		AActor* Actor = *It;
		if (Actor)
		{
			Actors.Add(MakeShared<FJsonValueObject>(ActorToJson(Actor)));
		}
	}

	OutResult->SetArrayField(TEXT("actors"), Actors);
	OutResult->SetNumberField(TEXT("count"), Actors.Num());
}
LAB_REGISTER("ue_actors_list", HandleActorsList)

// =============================================================================
// ue_actors_spawn
//   params: class_path (string, required), location?, rotation?, name?
// =============================================================================
static void HandleActorsSpawn(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString ClassPath;
	if (!Params->TryGetStringField(TEXT("class_path"), ClassPath) || ClassPath.IsEmpty())
	{
		OutError = TEXT("'class_path' is required.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	UEditorActorSubsystem* ActorSubsystem = GetActorSubsystem(OutError, OutCode);
	if (!ActorSubsystem)
	{
		return;
	}

	// Resolve the class. Accept either a UClass path or a Blueprint asset path
	// (in which case we resolve the generated class).
	UClass* SpawnClass = nullptr;

	// Try a direct UClass load first.
	SpawnClass = LoadObject<UClass>(nullptr, *ClassPath);

	if (!SpawnClass)
	{
		// Maybe it's a Blueprint asset path: load the object and take its
		// GeneratedClass via the "_C" convention.
		FString ClassPathC = ClassPath;
		if (!ClassPathC.EndsWith(TEXT("_C")))
		{
			// /Game/Path/BP_Foo.BP_Foo  ->  /Game/Path/BP_Foo.BP_Foo_C
			ClassPathC = ClassPath + TEXT("_C");
		}
		SpawnClass = LoadObject<UClass>(nullptr, *ClassPathC);
	}

	if (!SpawnClass)
	{
		// Last resort: try resolving as a native class by short name.
		SpawnClass = FindFirstObjectSafe<UClass>(*ClassPath);
	}

	if (!SpawnClass)
	{
		OutError = FString::Printf(TEXT("Could not resolve class from '%s'."), *ClassPath);
		OutCode = TEXT("BAD_CLASS");
		return;
	}

	FVector Location = FVector::ZeroVector;
	FLABUtils::VectorFromField(Params, TEXT("location"), Location); // optional

	FRotator Rotation = FRotator::ZeroRotator;
	FLABUtils::RotatorFromField(Params, TEXT("rotation"), Rotation); // optional

	AActor* Spawned = ActorSubsystem->SpawnActorFromClass(SpawnClass, Location, Rotation, /*bTransient*/ false);
	if (!Spawned)
	{
		OutError = FString::Printf(TEXT("Failed to spawn actor of class '%s'."), *SpawnClass->GetName());
		OutCode = TEXT("SPAWN_FAILED");
		return;
	}

	// Optional label override.
	FString DesiredName;
	if (Params->TryGetStringField(TEXT("name"), DesiredName) && !DesiredName.IsEmpty())
	{
		Spawned->SetActorLabel(DesiredName);
	}

	OutResult->SetObjectField(TEXT("actor"), ActorToJson(Spawned));
}
LAB_REGISTER("ue_actors_spawn", HandleActorsSpawn)

// =============================================================================
// ue_actors_set_transform
//   params: name (string, required), location?, rotation?, scale?
// =============================================================================
static void HandleActorsSetTransform(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString Name;
	if (!Params->TryGetStringField(TEXT("name"), Name) || Name.IsEmpty())
	{
		OutError = TEXT("'name' is required.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	UWorld* World = GetEditorWorldChecked(OutError, OutCode);
	if (!World)
	{
		return;
	}

	AActor* Actor = FindActorByName(World, Name);
	if (!Actor)
	{
		OutError = FString::Printf(TEXT("Actor '%s' not found."), *Name);
		OutCode = TEXT("NOT_FOUND");
		return;
	}

	FTransform Xf = Actor->GetActorTransform();

	FVector Location;
	if (FLABUtils::VectorFromField(Params, TEXT("location"), Location))
	{
		Xf.SetLocation(Location);
	}

	FRotator Rotation;
	if (FLABUtils::RotatorFromField(Params, TEXT("rotation"), Rotation))
	{
		Xf.SetRotation(Rotation.Quaternion());
	}

	FVector Scale;
	if (FLABUtils::VectorFromField(Params, TEXT("scale"), Scale))
	{
		Xf.SetScale3D(Scale);
	}

#if WITH_EDITOR
	Actor->Modify();
#endif
	Actor->SetActorTransform(Xf);

	OutResult->SetObjectField(TEXT("actor"), ActorToJson(Actor));
}
LAB_REGISTER("ue_actors_set_transform", HandleActorsSetTransform)

// =============================================================================
// ue_actors_set_property
//   params: name (string, required), prop (string, required), value (any, required)
// =============================================================================
static void HandleActorsSetProperty(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString Name;
	if (!Params->TryGetStringField(TEXT("name"), Name) || Name.IsEmpty())
	{
		OutError = TEXT("'name' is required.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString PropName;
	if (!Params->TryGetStringField(TEXT("prop"), PropName) || PropName.IsEmpty())
	{
		OutError = TEXT("'prop' is required.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	const TSharedPtr<FJsonValue> Value = Params->TryGetField(TEXT("value"));
	if (!Value.IsValid())
	{
		OutError = TEXT("'value' is required.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	UWorld* World = GetEditorWorldChecked(OutError, OutCode);
	if (!World)
	{
		return;
	}

	AActor* Actor = FindActorByName(World, Name);
	if (!Actor)
	{
		OutError = FString::Printf(TEXT("Actor '%s' not found."), *Name);
		OutCode = TEXT("NOT_FOUND");
		return;
	}

#if WITH_EDITOR
	Actor->Modify();
#endif

	if (!SetPropertyFromJson(Actor, PropName, Value, OutError, OutCode))
	{
		// OutError / OutCode already filled.
		return;
	}

	OutResult->SetStringField(TEXT("actor"), Actor->GetActorLabel());
	OutResult->SetStringField(TEXT("prop"), PropName);
	OutResult->SetBoolField(TEXT("set"), true);
}
LAB_REGISTER("ue_actors_set_property", HandleActorsSetProperty)

// =============================================================================
// ue_actors_get_properties
//   params: name (string, required)
//   returns a flat string->string map of every UPROPERTY on the actor.
// =============================================================================
static void HandleActorsGetProperties(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString Name;
	if (!Params->TryGetStringField(TEXT("name"), Name) || Name.IsEmpty())
	{
		OutError = TEXT("'name' is required.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	UWorld* World = GetEditorWorldChecked(OutError, OutCode);
	if (!World)
	{
		return;
	}

	AActor* Actor = FindActorByName(World, Name);
	if (!Actor)
	{
		OutError = FString::Printf(TEXT("Actor '%s' not found."), *Name);
		OutCode = TEXT("NOT_FOUND");
		return;
	}

	TSharedPtr<FJsonObject> PropsObj = MakeShared<FJsonObject>();
	int32 Count = 0;
	for (TFieldIterator<FProperty> It(Actor->GetClass()); It; ++It)
	{
		FProperty* Prop = *It;
		if (!Prop)
		{
			continue;
		}
		PropsObj->SetField(Prop->GetName(), PropertyToJson(Actor, Prop));
		++Count;
	}

	OutResult->SetStringField(TEXT("actor"), Actor->GetActorLabel());
	OutResult->SetStringField(TEXT("class"), Actor->GetClass() ? Actor->GetClass()->GetName() : TEXT(""));
	OutResult->SetObjectField(TEXT("properties"), PropsObj);
	OutResult->SetNumberField(TEXT("count"), Count);
}
LAB_REGISTER("ue_actors_get_properties", HandleActorsGetProperties)

// =============================================================================
// ue_actors_delete
//   params: name (string, required)
// =============================================================================
static void HandleActorsDelete(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString Name;
	if (!Params->TryGetStringField(TEXT("name"), Name) || Name.IsEmpty())
	{
		OutError = TEXT("'name' is required.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	UEditorActorSubsystem* ActorSubsystem = GetActorSubsystem(OutError, OutCode);
	if (!ActorSubsystem)
	{
		return;
	}

	UWorld* World = GetEditorWorldChecked(OutError, OutCode);
	if (!World)
	{
		return;
	}

	AActor* Actor = FindActorByName(World, Name);
	if (!Actor)
	{
		OutError = FString::Printf(TEXT("Actor '%s' not found."), *Name);
		OutCode = TEXT("NOT_FOUND");
		return;
	}

	const FString DeletedLabel = Actor->GetActorLabel();
	const bool bDeleted = ActorSubsystem->DestroyActor(Actor);
	if (!bDeleted)
	{
		OutError = FString::Printf(TEXT("Failed to destroy actor '%s'."), *Name);
		OutCode = TEXT("DELETE_FAILED");
		return;
	}

	OutResult->SetStringField(TEXT("deleted"), DeletedLabel);
	OutResult->SetBoolField(TEXT("ok"), true);
}
LAB_REGISTER("ue_actors_delete", HandleActorsDelete)

// =============================================================================
// ue_level_list
//   Lists every World asset known to the asset registry.
// =============================================================================
static void HandleLevelList(const TSharedPtr<FJsonObject>& /*Params*/, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	IAssetRegistry& Registry = GetAssetRegistry();

	FARFilter Filter;
	Filter.ClassPaths.Add(UWorld::StaticClass()->GetClassPathName());
	Filter.bRecursiveClasses = true;

	TArray<FAssetData> Assets;
	Registry.GetAssets(Filter, Assets);

	TArray<TSharedPtr<FJsonValue>> Levels;
	for (const FAssetData& Data : Assets)
	{
		Levels.Add(MakeShared<FJsonValueObject>(AssetDataToJson(Data)));
	}

	// Also surface the currently loaded editor world, if any.
	if (GEditor)
	{
		if (UWorld* CurrentWorld = GEditor->GetEditorWorldContext().World())
		{
			OutResult->SetStringField(TEXT("current_level"), CurrentWorld->GetPathName());
		}
	}

	OutResult->SetArrayField(TEXT("levels"), Levels);
	OutResult->SetNumberField(TEXT("count"), Levels.Num());

	if (Levels.Num() == 0)
	{
		// Not an error, but hint that the registry may still be scanning.
		OutResult->SetStringField(TEXT("note"), TEXT("No World assets found (asset registry may still be loading)."));
	}

	// OutError/OutCode untouched on success.
	(void)OutError; (void)OutCode;
}
LAB_REGISTER("ue_level_list", HandleLevelList)

// =============================================================================
// ue_level_load
//   params: path (string, required) — package path or object path of the level.
// =============================================================================
static void HandleLevelLoad(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString Path;
	if (!Params->TryGetStringField(TEXT("path"), Path) || Path.IsEmpty())
	{
		OutError = TEXT("'path' is required.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	// LoadLevel lives on ULevelEditorSubsystem (module LevelEditor), NOT on
	// UEditorAssetSubsystem. Fetch it via GEditor.
	if (!GEditor)
	{
		OutError = TEXT("GEditor is not available.");
		OutCode = TEXT("NO_EDITOR");
		return;
	}

	ULevelEditorSubsystem* LevelSub = GEditor->GetEditorSubsystem<ULevelEditorSubsystem>();
	if (!LevelSub)
	{
		OutError = TEXT("LevelEditorSubsystem is not available.");
		OutCode = TEXT("NO_SUBSYSTEM");
		return;
	}

	// Normalize to a package path the editor map loader understands.
	// ULevelEditorSubsystem::LoadLevel accepts a package path like
	// "/Game/Maps/MyLevel".
	FString PackagePath = Path;

	// If an object path was supplied (".." with a dot), reduce to the package.
	if (PackagePath.Contains(TEXT(".")))
	{
		PackagePath = FPackageName::ObjectPathToPackageName(PackagePath);
	}

	const bool bLoaded = LevelSub->LoadLevel(PackagePath);
	if (!bLoaded)
	{
		OutError = FString::Printf(TEXT("Failed to load level '%s'."), *PackagePath);
		OutCode = TEXT("LOAD_FAILED");
		return;
	}

	OutResult->SetStringField(TEXT("loaded"), PackagePath);
	OutResult->SetBoolField(TEXT("ok"), true);
}
LAB_REGISTER("ue_level_load", HandleLevelLoad)

// =============================================================================
// ue_assets_list
//   params: path? (string, default "/Game") — package path to enumerate.
// =============================================================================
static void HandleAssetsList(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	FString Path = TEXT("/Game");
	if (Params.IsValid())
	{
		FString Provided;
		if (Params->TryGetStringField(TEXT("path"), Provided) && !Provided.IsEmpty())
		{
			Path = Provided;
		}
	}

	IAssetRegistry& Registry = GetAssetRegistry();

	TArray<FAssetData> Assets;
	Registry.GetAssetsByPath(FName(*Path), Assets, /*bRecursive*/ true);

	TArray<TSharedPtr<FJsonValue>> Out;
	for (const FAssetData& Data : Assets)
	{
		Out.Add(MakeShared<FJsonValueObject>(AssetDataToJson(Data)));
	}

	OutResult->SetStringField(TEXT("path"), Path);
	OutResult->SetArrayField(TEXT("assets"), Out);
	OutResult->SetNumberField(TEXT("count"), Out.Num());

	(void)OutError; (void)OutCode;
}
LAB_REGISTER("ue_assets_list", HandleAssetsList)

// =============================================================================
// ue_assets_search
//   params: query (string, required) — case-insensitive substring matched
//           against asset name / package path. Optional path? to scope.
// =============================================================================
static void HandleAssetsSearch(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString Query;
	if (!Params->TryGetStringField(TEXT("query"), Query) || Query.IsEmpty())
	{
		OutError = TEXT("'query' is required.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString ScopePath = TEXT("/Game");
	{
		FString Provided;
		if (Params->TryGetStringField(TEXT("path"), Provided) && !Provided.IsEmpty())
		{
			ScopePath = Provided;
		}
	}

	IAssetRegistry& Registry = GetAssetRegistry();

	TArray<FAssetData> Assets;
	Registry.GetAssetsByPath(FName(*ScopePath), Assets, /*bRecursive*/ true);

	const FString QueryLower = Query.ToLower();

	TArray<TSharedPtr<FJsonValue>> Out;
	for (const FAssetData& Data : Assets)
	{
		const FString NameLower = Data.AssetName.ToString().ToLower();
		const FString PackageLower = Data.PackageName.ToString().ToLower();
		if (NameLower.Contains(QueryLower) || PackageLower.Contains(QueryLower))
		{
			Out.Add(MakeShared<FJsonValueObject>(AssetDataToJson(Data)));
		}
	}

	OutResult->SetStringField(TEXT("query"), Query);
	OutResult->SetStringField(TEXT("scope"), ScopePath);
	OutResult->SetArrayField(TEXT("assets"), Out);
	OutResult->SetNumberField(TEXT("count"), Out.Num());
}
LAB_REGISTER("ue_assets_search", HandleAssetsSearch)

// =============================================================================
// ue_assets_save_all
//   Saves all dirty packages (no source-control prompt).
// =============================================================================
static void HandleAssetsSaveAll(const TSharedPtr<FJsonObject>& /*Params*/, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	UEditorAssetSubsystem* AssetSubsystem = GetAssetSubsystem(OutError, OutCode);
	if (!AssetSubsystem)
	{
		return;
	}

	// SaveDirectory("/Game", bOnlyIfIsDirty=true, bRecursive=true) walks the
	// content tree and saves only modified packages.
	const bool bSaved = AssetSubsystem->SaveDirectory(TEXT("/Game"), /*bOnlyIfIsDirty*/ true, /*bRecursive*/ true);

	OutResult->SetBoolField(TEXT("ok"), bSaved);
	if (!bSaved)
	{
		// Report as a soft note rather than a hard error: some packages may
		// legitimately refuse to save (e.g. read-only), but the operation ran.
		OutResult->SetStringField(TEXT("note"), TEXT("SaveDirectory returned false; one or more packages may not have saved."));
	}
}
LAB_REGISTER("ue_assets_save_all", HandleAssetsSaveAll)

// =============================================================================
// ue_class_info
//   params: class_name (string, required) — short name, native path, or BP path.
//   returns: name, path, parent chain, and the class's UPROPERTY list.
// =============================================================================
static void HandleClassInfo(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult,
	FString& OutError, FString& OutCode)
{
	if (!Params.IsValid())
	{
		OutError = TEXT("Missing params.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	FString ClassName;
	if (!Params->TryGetStringField(TEXT("class_name"), ClassName) || ClassName.IsEmpty())
	{
		OutError = TEXT("'class_name' is required.");
		OutCode = TEXT("BAD_PARAMS");
		return;
	}

	// Resolve the class via several strategies.
	UClass* Cls = nullptr;

	// 1. Full path load (native or BP generated class path).
	Cls = LoadObject<UClass>(nullptr, *ClassName);

	// 2. Blueprint asset path -> generated class.
	if (!Cls && !ClassName.EndsWith(TEXT("_C")) && ClassName.Contains(TEXT(".")))
	{
		Cls = LoadObject<UClass>(nullptr, *(ClassName + TEXT("_C")));
	}

	// 3. Short native name lookup.
	if (!Cls)
	{
		Cls = FindFirstObjectSafe<UClass>(*ClassName);
	}

	if (!Cls)
	{
		OutError = FString::Printf(TEXT("Could not resolve class '%s'."), *ClassName);
		OutCode = TEXT("BAD_CLASS");
		return;
	}

	OutResult->SetStringField(TEXT("name"), Cls->GetName());
	OutResult->SetStringField(TEXT("path"), Cls->GetPathName());

	// Parent chain (immediate -> root).
	TArray<TSharedPtr<FJsonValue>> Parents;
	for (UClass* Super = Cls->GetSuperClass(); Super; Super = Super->GetSuperClass())
	{
		Parents.Add(MakeShared<FJsonValueString>(Super->GetName()));
	}
	OutResult->SetArrayField(TEXT("parents"), Parents);
	if (Parents.Num() > 0)
	{
		OutResult->SetStringField(TEXT("parent"),
			Cls->GetSuperClass() ? Cls->GetSuperClass()->GetName() : TEXT(""));
	}

	// Property list: name + C++ type (CPPType) for each UPROPERTY.
	TArray<TSharedPtr<FJsonValue>> Props;
	for (TFieldIterator<FProperty> It(Cls); It; ++It)
	{
		FProperty* Prop = *It;
		if (!Prop)
		{
			continue;
		}
		TSharedPtr<FJsonObject> PropObj = MakeShared<FJsonObject>();
		PropObj->SetStringField(TEXT("name"), Prop->GetName());
		PropObj->SetStringField(TEXT("type"), Prop->GetCPPType());
		Props.Add(MakeShared<FJsonValueObject>(PropObj));
	}
	OutResult->SetArrayField(TEXT("properties"), Props);
	OutResult->SetNumberField(TEXT("property_count"), Props.Num());

	OutResult->SetBoolField(TEXT("is_blueprint"),
		Cls->ClassGeneratedBy != nullptr);
}
LAB_REGISTER("ue_class_info", HandleClassInfo)
