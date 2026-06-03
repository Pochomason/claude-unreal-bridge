// LocalAIBridge Blueprint introspection handlers.
//
// Read-only Blueprint inspection actions:
//   ue_bp_read_context   - load a UBlueprint and report parent class, variables
//                          (NewVariables), functions, SCS components, and graphs.
//   ue_bp_list_variables - report just the member variables (NewVariables) of a
//                          Blueprint, with type + default-value metadata.
//
// All handlers are read-only: they never mutate, compile, or save the asset.
// Everything is wrapped defensively; the core also wraps Dispatch in try/catch.

#include "LABCommands.h"
#include "LABUtils.h"

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "UObject/UnrealType.h"
#include "UObject/Class.h"

#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/SCS_Node.h"
#include "Components/ActorComponent.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphSchema.h"

#include "UObject/SoftObjectPath.h"
#include "Misc/PackageName.h"

namespace
{
	// -- shared helpers ------------------------------------------------------

	/**
	 * Resolve a "bp_path" param to a loaded UBlueprint.
	 * Accepts a /Game/... object path (with or without a .Asset suffix).
	 * On failure returns nullptr and fills OutError/OutCode.
	 */
	UBlueprint* LoadBlueprintFromParams(const TSharedPtr<FJsonObject>& Params, FString& OutError, FString& OutCode)
	{
		if (!Params.IsValid())
		{
			OutError = TEXT("Missing params object.");
			OutCode = TEXT("BAD_PARAMS");
			return nullptr;
		}

		FString BPPath;
		if (!Params->TryGetStringField(TEXT("bp_path"), BPPath) || BPPath.IsEmpty())
		{
			OutError = TEXT("Missing required string param 'bp_path'.");
			OutCode = TEXT("BAD_PARAMS");
			return nullptr;
		}

		BPPath.TrimStartAndEndInline();

		// Normalize: if the caller passed a package path without an object name
		// (e.g. "/Game/Blueprints/BP_Foo"), append ".BP_Foo" so LoadObject works.
		FString ObjectPath = BPPath;
		if (!ObjectPath.Contains(TEXT(".")))
		{
			FString AssetName = FPackageName::GetShortName(ObjectPath);
			ObjectPath = ObjectPath + TEXT(".") + AssetName;
		}

		UObject* Loaded = nullptr;

		// Prefer StaticLoadObject so we get a clear failure instead of an ensure.
		Loaded = StaticLoadObject(UBlueprint::StaticClass(), nullptr, *ObjectPath);
		if (!Loaded)
		{
			// Fall back to a soft-object-path try in case the suffix differed.
			FSoftObjectPath SoftPath(ObjectPath);
			Loaded = SoftPath.TryLoad();
		}

		UBlueprint* Blueprint = Cast<UBlueprint>(Loaded);
		if (!Blueprint)
		{
			OutError = FString::Printf(TEXT("Could not load a UBlueprint at '%s'."), *BPPath);
			OutCode = TEXT("NOT_FOUND");
			return nullptr;
		}

		return Blueprint;
	}

	/** Human-readable name of a UClass (or "None"). */
	FString SafeClassName(const UClass* Class)
	{
		return Class ? Class->GetName() : TEXT("None");
	}

	/** Full path name of a UClass (or empty). */
	FString SafeClassPath(const UClass* Class)
	{
		return Class ? Class->GetPathName() : FString();
	}

	/**
	 * Best-effort friendly type string for an FBPVariableDescription's pin type.
	 * Uses the FEdGraphPinType category/subcategory which is what the BP editor
	 * stores; this is robust across engine versions without needing the schema.
	 */
	FString PinTypeToString(const FEdGraphPinType& PinType)
	{
		FString Base = PinType.PinCategory.ToString();

		// Sub-category object (struct/class/object/interface) gives the concrete type.
		if (PinType.PinSubCategoryObject.IsValid())
		{
			Base += TEXT(":") + PinType.PinSubCategoryObject->GetName();
		}
		else if (!PinType.PinSubCategory.IsNone())
		{
			Base += TEXT(":") + PinType.PinSubCategory.ToString();
		}

		// Container decoration.
		switch (PinType.ContainerType)
		{
		case EPinContainerType::Array:  Base += TEXT("[]"); break;
		case EPinContainerType::Set:    Base = TEXT("Set<") + Base + TEXT(">"); break;
		case EPinContainerType::Map:
		{
			FString ValueStr = PinType.PinValueType.TerminalCategory.ToString();
			if (PinType.PinValueType.TerminalSubCategoryObject.IsValid())
			{
				ValueStr += TEXT(":") + PinType.PinValueType.TerminalSubCategoryObject->GetName();
			}
			Base = TEXT("Map<") + Base + TEXT(",") + ValueStr + TEXT(">");
			break;
		}
		default:
			break;
		}

		return Base;
	}

	/** Build a JSON object describing a single BP member variable. */
	TSharedPtr<FJsonObject> VariableToJson(const FBPVariableDescription& Var)
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("name"), Var.VarName.ToString());
		Obj->SetStringField(TEXT("type"), PinTypeToString(Var.VarType));
		Obj->SetStringField(TEXT("category"), Var.Category.ToString());

		// Default value as authored in the BP details panel (may be empty).
		if (!Var.DefaultValue.IsEmpty())
		{
			Obj->SetStringField(TEXT("default_value"), Var.DefaultValue);
		}

		// A few commonly useful property-flag derived booleans.
		const uint64 Flags = Var.PropertyFlags;
		Obj->SetBoolField(TEXT("instance_editable"), (Flags & CPF_Edit) != 0 && (Flags & CPF_DisableEditOnInstance) == 0);
		Obj->SetBoolField(TEXT("blueprint_readonly"), (Flags & CPF_BlueprintReadOnly) != 0);
		Obj->SetBoolField(TEXT("expose_on_spawn"), (Flags & CPF_ExposeOnSpawn) != 0);
		Obj->SetBoolField(TEXT("private"), (Flags & CPF_DisableEditOnInstance) != 0);
		Obj->SetBoolField(TEXT("replicated"), (Flags & CPF_Net) != 0);

		return Obj;
	}

	/** Recursively describe an SCS node (component) and its children. */
	TSharedPtr<FJsonObject> SCSNodeToJson(const USCS_Node* Node)
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		if (!Node)
		{
			return Obj;
		}

		Obj->SetStringField(TEXT("name"), Node->GetVariableName().ToString());

		const UClass* CompClass = Node->ComponentClass;
		Obj->SetStringField(TEXT("class"), SafeClassName(CompClass));
		Obj->SetStringField(TEXT("class_path"), SafeClassPath(CompClass));

		// Attach parent socket, if any.
		if (Node->AttachToName != NAME_None)
		{
			Obj->SetStringField(TEXT("attach_socket"), Node->AttachToName.ToString());
		}

		// Children (recurse).
		const TArray<USCS_Node*>& ChildNodes = Node->GetChildNodes();
		if (ChildNodes.Num() > 0)
		{
			TArray<TSharedPtr<FJsonValue>> Children;
			for (const USCS_Node* Child : ChildNodes)
			{
				if (Child)
				{
					Children.Add(MakeShared<FJsonValueObject>(SCSNodeToJson(Child)));
				}
			}
			Obj->SetArrayField(TEXT("children"), Children);
		}

		return Obj;
	}
}

// ===========================================================================
//  ue_bp_read_context
// ===========================================================================

static void HandleBPReadContext(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	UBlueprint* Blueprint = LoadBlueprintFromParams(Params, OutError, OutCode);
	if (!Blueprint)
	{
		return; // OutError/OutCode already set.
	}

	OutResult->SetStringField(TEXT("name"), Blueprint->GetName());
	OutResult->SetStringField(TEXT("path"), Blueprint->GetPathName());
	OutResult->SetStringField(TEXT("blueprint_type"), StaticEnum<EBlueprintType>()
		? StaticEnum<EBlueprintType>()->GetNameStringByValue((int64)Blueprint->BlueprintType)
		: FString::FromInt((int32)Blueprint->BlueprintType));

	// ---- Parent class ----------------------------------------------------
	{
		const UClass* ParentClass = Blueprint->ParentClass;
		OutResult->SetStringField(TEXT("parent_class"), SafeClassName(ParentClass));
		OutResult->SetStringField(TEXT("parent_class_path"), SafeClassPath(ParentClass));
	}

	// Generated class path (the runtime class), handy for spawning.
	if (Blueprint->GeneratedClass)
	{
		OutResult->SetStringField(TEXT("generated_class_path"), Blueprint->GeneratedClass->GetPathName());
	}

	// ---- Variables (NewVariables) ----------------------------------------
	{
		TArray<TSharedPtr<FJsonValue>> Vars;
		for (const FBPVariableDescription& Var : Blueprint->NewVariables)
		{
			Vars.Add(MakeShared<FJsonValueObject>(VariableToJson(Var)));
		}
		OutResult->SetArrayField(TEXT("variables"), Vars);
		OutResult->SetNumberField(TEXT("variable_count"), Vars.Num());
	}

	// ---- Functions (user-authored function graphs) -----------------------
	{
		TArray<TSharedPtr<FJsonValue>> Functions;
		for (const UEdGraph* Graph : Blueprint->FunctionGraphs)
		{
			if (!Graph)
			{
				continue;
			}
			TSharedPtr<FJsonObject> FnObj = MakeShared<FJsonObject>();
			FnObj->SetStringField(TEXT("name"), Graph->GetName());
			FnObj->SetNumberField(TEXT("node_count"), Graph->Nodes.Num());
			Functions.Add(MakeShared<FJsonValueObject>(FnObj));
		}
		OutResult->SetArrayField(TEXT("functions"), Functions);
		OutResult->SetNumberField(TEXT("function_count"), Functions.Num());
	}

	// ---- Macros ----------------------------------------------------------
	{
		TArray<TSharedPtr<FJsonValue>> Macros;
		for (const UEdGraph* Graph : Blueprint->MacroGraphs)
		{
			if (!Graph)
			{
				continue;
			}
			TSharedPtr<FJsonObject> MObj = MakeShared<FJsonObject>();
			MObj->SetStringField(TEXT("name"), Graph->GetName());
			MObj->SetNumberField(TEXT("node_count"), Graph->Nodes.Num());
			Macros.Add(MakeShared<FJsonValueObject>(MObj));
		}
		OutResult->SetArrayField(TEXT("macros"), Macros);
	}

	// ---- Components via SimpleConstructionScript (SCS) --------------------
	{
		TArray<TSharedPtr<FJsonValue>> Components;
		if (Blueprint->SimpleConstructionScript)
		{
			// RootNodes are the top-level SCS components; children recurse inside.
			const TArray<USCS_Node*>& RootNodes = Blueprint->SimpleConstructionScript->GetRootNodes();
			for (const USCS_Node* Node : RootNodes)
			{
				if (Node)
				{
					Components.Add(MakeShared<FJsonValueObject>(SCSNodeToJson(Node)));
				}
			}
		}
		OutResult->SetArrayField(TEXT("components"), Components);
		OutResult->SetNumberField(TEXT("component_count"), Components.Num());
	}

	// ---- Graphs (event graphs / ubergraphs) ------------------------------
	{
		TArray<TSharedPtr<FJsonValue>> Graphs;
		for (const UEdGraph* Graph : Blueprint->UbergraphPages)
		{
			if (!Graph)
			{
				continue;
			}
			TSharedPtr<FJsonObject> GObj = MakeShared<FJsonObject>();
			GObj->SetStringField(TEXT("name"), Graph->GetName());
			GObj->SetStringField(TEXT("kind"), TEXT("EventGraph"));
			GObj->SetNumberField(TEXT("node_count"), Graph->Nodes.Num());
			Graphs.Add(MakeShared<FJsonValueObject>(GObj));
		}
		OutResult->SetArrayField(TEXT("graphs"), Graphs);
		OutResult->SetNumberField(TEXT("graph_count"), Graphs.Num());
	}

	// ---- Implemented interfaces ------------------------------------------
	{
		TArray<TSharedPtr<FJsonValue>> Interfaces;
		for (const FBPInterfaceDescription& Iface : Blueprint->ImplementedInterfaces)
		{
			if (Iface.Interface)
			{
				Interfaces.Add(MakeShared<FJsonValueString>(Iface.Interface->GetPathName()));
			}
		}
		OutResult->SetArrayField(TEXT("interfaces"), Interfaces);
	}
}
LAB_REGISTER("ue_bp_read_context", HandleBPReadContext)

// ===========================================================================
//  ue_bp_list_variables
// ===========================================================================

static void HandleBPListVariables(const TSharedPtr<FJsonObject>& Params, TSharedPtr<FJsonObject>& OutResult, FString& OutError, FString& OutCode)
{
	UBlueprint* Blueprint = LoadBlueprintFromParams(Params, OutError, OutCode);
	if (!Blueprint)
	{
		return; // OutError/OutCode already set.
	}

	OutResult->SetStringField(TEXT("name"), Blueprint->GetName());
	OutResult->SetStringField(TEXT("path"), Blueprint->GetPathName());

	TArray<TSharedPtr<FJsonValue>> Vars;
	for (const FBPVariableDescription& Var : Blueprint->NewVariables)
	{
		Vars.Add(MakeShared<FJsonValueObject>(VariableToJson(Var)));
	}
	OutResult->SetArrayField(TEXT("variables"), Vars);
	OutResult->SetNumberField(TEXT("variable_count"), Vars.Num());
}
LAB_REGISTER("ue_bp_list_variables", HandleBPListVariables)
