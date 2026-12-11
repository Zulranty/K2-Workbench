#include "MCPCommandHandler.h"

#include "BlueprintEditor.h"
#include "Components/SceneComponent.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/InheritableComponentHandler.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "GameFramework/Actor.h"
#include "K2Node_Event.h"
#include "Kismet2/ComponentEditorUtils.h"
#include "MCPBlueprintEdit.h"
#include "MCPResponse.h"
#include "Misc/PackageName.h"
#include "SubobjectDataSubsystem.h"

namespace
{
	UClass* ResolveBlueprintClass(FString Path)
	{
		if (Path.StartsWith(TEXT("/Game/")) && !Path.Contains(TEXT(".")))
		{
			Path += TEXT(".") + FPackageName::GetShortName(Path) + TEXT("_C");
		}
		if (auto* Class = LoadObject<UClass>(nullptr, *Path)) return Class;
		if (auto* Blueprint = LoadObject<UBlueprint>(nullptr, *Path)) return Blueprint->GeneratedClass;
		return nullptr;
	}

	FString FieldString(const FJsonObject& Params, const TCHAR* Field)
	{
		FString Value;
		Params.TryGetStringField(Field, Value);
		return Value;
	}

	struct FComponentEntry
	{
		FName Name;
		FName Parent;
		USCS_Node* Node = nullptr;
		const UActorComponent* Template = nullptr;
		bool bInherited = false;
		bool bRoot = false;
	};

	FName ComponentName(const UActorComponent* Component)
	{
		if (!Component) return NAME_None;
		const FName Variable = FComponentEditorUtils::FindVariableNameGivenComponentInstance(Component);
		return Variable.IsNone() ? Component->GetFName() : Variable;
	}

	TArray<FComponentEntry> ComponentHierarchy(UBlueprint& Blueprint)
	{
		TArray<FComponentEntry> Components;
		auto* Generated = Cast<UBlueprintGeneratedClass>(Blueprint.GeneratedClass);
		auto* Script = Blueprint.SimpleConstructionScript.Get();
		const auto* Defaults = Generated ? Cast<AActor>(Generated->GetDefaultObject()) : nullptr;
		if (!Defaults || !Script) return Components;

		USCS_Node* RootNode = nullptr;
		const auto* Root = Script->GetSceneRootComponentTemplate(true, &RootNode);
		const FName RootName = RootNode ? RootNode->GetVariableName() : ComponentName(Root);
		for (const UActorComponent* Component : Defaults->GetComponents())
		{
			if (!Component || Component->CreationMethod != EComponentCreationMethod::Native) continue;
			const auto* Scene = Cast<USceneComponent>(Component);
			Components.Add({ ComponentName(Component), Scene ? ComponentName(Scene->GetAttachParent()) : NAME_None,
				nullptr, Component, true, Component == Root });
		}
		for (auto* Owner = &Blueprint; Owner; Owner = UBlueprint::GetBlueprintFromClass(Owner->ParentClass))
		{
			auto* OwnerScript = Owner->SimpleConstructionScript.Get();
			if (!OwnerScript) continue;
			for (USCS_Node* Node : OwnerScript->GetAllNodes())
			{
				if (!Node || !Node->ComponentTemplate || (Node == OwnerScript->GetDefaultSceneRootNode() && Node != RootNode))
					continue;
				const auto* Template = Node->GetActualComponentTemplate(Generated);
				FName Parent = Node->ParentComponentOrVariableName;
				if (const auto* LocalParent = OwnerScript->FindParentNode(Node))
					Parent = LocalParent->GetVariableName();
				else if (Parent.IsNone() && Node != RootNode && Cast<USceneComponent>(Template))
					Parent = RootName;
				Components.Add({ Node->GetVariableName(), Parent, Node, Template, Owner != &Blueprint, Node == RootNode });
			}
		}
		return Components;
	}

	TSharedRef<FJsonObject> DescribeStructure(UBlueprint& Blueprint)
	{
		const auto Result = MakeShared<FJsonObject>();
		Result->SetStringField(TEXT("parent"), GetPathNameSafe(Blueprint.ParentClass));
		TArray<TSharedPtr<FJsonValue>> Interfaces;
		for (const auto& Entry : Blueprint.ImplementedInterfaces)
		{
			const auto Item = MakeShared<FJsonObject>();
			Item->SetStringField(TEXT("path"), GetPathNameSafe(Entry.Interface));
			TArray<TSharedPtr<FJsonValue>> Graphs;
			for (const UEdGraph* Graph : Entry.Graphs)
				if (Graph) Graphs.Add(MakeShared<FJsonValueString>(Graph->GetName()));
			Item->SetArrayField(TEXT("graphs"), MoveTemp(Graphs));
			Interfaces.Add(MakeShared<FJsonValueObject>(Item));
		}
		Result->SetArrayField(TEXT("interfaces"), MoveTemp(Interfaces));

		TArray<TSharedPtr<FJsonValue>> Components;
		const auto* Overrides = Blueprint.GetInheritableComponentHandler(false);
		for (const auto& Component : ComponentHierarchy(Blueprint))
		{
			const auto Item = MakeShared<FJsonObject>();
			Item->SetStringField(TEXT("name"), Component.Name.ToString());
			if (Component.Template) Item->SetStringField(TEXT("class"), Component.Template->GetClass()->GetPathName());
			Item->SetBoolField(TEXT("inherited"), Component.bInherited);
			Item->SetBoolField(TEXT("root"), Component.bRoot);
			if (!Component.Parent.IsNone()) Item->SetStringField(TEXT("parent"), Component.Parent.ToString());
			if (Component.Node)
			{
				Item->SetStringField(TEXT("socket"), Component.Node->AttachToName.ToString());
				Item->SetBoolField(TEXT("override"), Component.bInherited && Overrides
					&& Overrides->GetOverridenComponentTemplate(FComponentKey(Component.Node)));
			}
			if (const auto* Scene = Cast<USceneComponent>(Component.Template))
				Item->SetStringField(TEXT("relativeTransform"), Scene->GetRelativeTransform().ToString());
			Components.Add(MakeShared<FJsonValueObject>(Item));
		}
		Result->SetArrayField(TEXT("components"), MoveTemp(Components));
		return Result;
	}

	const FComponentEntry* FindComponent(const TArray<FComponentEntry>& Components, const FName Name)
	{
		const FComponentEntry* Found = nullptr;
		for (const auto& Entry : Components)
		{
			if (Entry.Name != Name) continue;
			if (Found) return nullptr;
			Found = &Entry;
		}
		return Found;
	}

	bool EditComponentOverride(UBlueprint& Blueprint, const FComponentEntry& Component, const FJsonObject& Params,
		bool bReset, FString& Error)
	{
		if (!Component.bInherited)
		{
			Error = TEXT("Component overrides apply to components inherited from another Blueprint");
			return false;
		}
		const FComponentKey Key(Component.Node);
		auto* Handler = Blueprint.GetInheritableComponentHandler(!bReset);
		if (bReset)
		{
			if (auto* Template = Handler ? Handler->GetOverridenComponentTemplate(Key) : nullptr)
			{
				Handler->SetFlags(RF_Transactional);
				Handler->Modify();
				Template->SetFlags(RF_Transactional);
				Template->Modify();
				Handler->RemoveOverridenComponentTemplate(Key);
			}
			return true;
		}
		if (!Handler)
		{
			Error = TEXT("Unreal could not allocate an inheritable component handler");
			return false;
		}
		Handler->SetFlags(RF_Transactional);
		Handler->Modify();
		auto* Template = Handler->GetOverridenComponentTemplate(Key);
		if (!Template) Template = Handler->CreateOverridenComponentTemplate(Key);
		if (!Template)
		{
			Error = TEXT("Unreal could not create the component override");
			return false;
		}
		Template->SetFlags(RF_Transactional);
		Template->Modify();
		const TSharedPtr<FJsonObject>* Properties = nullptr;
		if (!Params.TryGetObjectField(TEXT("properties"), Properties)) return true;
		for (const auto& Field : (*Properties)->Values)
		{
			const FString Name(Field.Key.Len(), *Field.Key);
			const auto* Property = Template->GetClass()->FindPropertyByName(FName(*Name));
			FString Value;
			if (!Property || !Property->HasAnyPropertyFlags(CPF_Edit)
				|| Property->HasAnyPropertyFlags(CPF_EditConst | CPF_Transient | CPF_DisableEditOnTemplate)
				|| !Field.Value->TryGetString(Value)
				|| !Property->ImportText_Direct(*Value, Property->ContainerPtrToValuePtr<void>(Template), Template, PPF_None))
			{
				Error = TEXT("Could not import override property ") + Name;
				return false;
			}
		}
		return true;
	}

	const USceneComponent* PreviewComponent(const FComponentEntry& Entry, AActor& Actor)
	{
		const auto* Property = FindFProperty<FObjectPropertyBase>(Actor.GetClass(), Entry.Name);
		if (const auto* Scene = Property ? Cast<USceneComponent>(Property->GetObjectPropertyValue_InContainer(&Actor)) : nullptr)
			return Scene;
		if (Entry.Node && Entry.Node->EditorComponentInstance.IsValid()) return Entry.Node->EditorComponentInstance.Get();
		for (const UActorComponent* Component : Actor.GetComponents())
			if (Component && ComponentName(Component) == Entry.Name) return Cast<USceneComponent>(Component);
		return nullptr;
	}

	bool EditComponent(UBlueprint& Blueprint, const FJsonObject& Params, const FString& Action, FString& Error)
	{
		const auto Components = ComponentHierarchy(Blueprint);
		const auto* Component = FindComponent(Components, FName(*FieldString(Params, TEXT("component"))));
		if (!Component || !Component->Node)
		{
			Error = TEXT("Select a unique Blueprint-declared component by name");
			return false;
		}
		if (Action == TEXT("override-component") || Action == TEXT("reset-component"))
			return EditComponentOverride(Blueprint, *Component, Params, Action == TEXT("reset-component"), Error);

		auto* Template = Cast<USceneComponent>(Component->Node->ComponentTemplate);
		if (Component->bInherited || !Template || Component->Node == Blueprint.SimpleConstructionScript->GetDefaultSceneRootNode())
		{
			Error = TEXT("Select a movable scene component declared by this Blueprint");
			return false;
		}
		auto& Script = *Blueprint.SimpleConstructionScript;
		if (Action == TEXT("set-component-root"))
		{
			if (Component->bRoot) return true;
			if (Components.ContainsByPredicate([](const auto& Entry) { return Entry.bRoot && Entry.bInherited; }))
			{
				Error = TEXT("The inherited scene root belongs to the parent Blueprint or native class");
				return false;
			}
			if (auto* Subsystem = USubobjectDataSubsystem::Get())
			{
				TArray<FSubobjectDataHandle> Handles;
				Subsystem->K2_GatherSubobjectDataForBlueprint(&Blueprint, Handles);
				const auto* Handle = Handles.FindByPredicate([Component](const auto& Candidate)
				{
					const auto* Data = Candidate.GetData();
					return Data && Data->GetComponentTemplate() == Component->Template;
				});
				if (Handle && Subsystem->MakeNewSceneRoot(Handles[0], *Handle, &Blueprint)) return true;
			}
			Error = TEXT("Unreal refused to make the component the scene root");
			return false;
		}

		const auto* Parent = FindComponent(Components, FName(*FieldString(Params, TEXT("parent"))));
		const auto* ParentTemplate = Parent ? Cast<USceneComponent>(Parent->Template) : nullptr;
		if (!ParentTemplate || Component->bRoot)
		{
			Error = TEXT("Select an existing scene component as parent. Change the root separately");
			return false;
		}
		TSet<FName> Visited;
		for (const auto* Ancestor = Parent; Ancestor; Ancestor = FindComponent(Components, Ancestor->Parent))
		{
			if (Ancestor == Component || Visited.Contains(Ancestor->Name))
			{
				Error = TEXT("Attachment would create a component cycle");
				return false;
			}
			Visited.Add(Ancestor->Name);
		}
		const bool bChangingParent = Component->Parent != Parent->Name;
		FString SocketName;
		const bool bSocketProvided = Params.TryGetStringField(TEXT("socket"), SocketName);
		const FName Socket = bSocketProvided ? FName(*SocketName) : bChangingParent ? NAME_None : Component->Node->AttachToName;
		if (!Socket.IsNone() && !ParentTemplate->DoesSocketExist(Socket))
		{
			Error = TEXT("The parent component does not have socket ") + Socket.ToString();
			return false;
		}
		if (!bChangingParent && Socket == Component->Node->AttachToName) return true;

		TOptional<FTransform> Relative;
		bool bKeepWorld = false;
		Params.TryGetBoolField(TEXT("keepWorld"), bKeepWorld);
		if (bKeepWorld)
		{
			const auto Toolkit = FKismetEditorUtilities::GetIBlueprintEditorForObject(&Blueprint, false);
			auto* Actor = Toolkit && Toolkit->GetToolkitFName() == TEXT("BlueprintEditor")
				? static_cast<FBlueprintEditor&>(*Toolkit).GetPreviewActor() : nullptr;
			const auto* SourceInstance = Actor ? PreviewComponent(*Component, *Actor) : nullptr;
			const auto* ParentInstance = Actor ? PreviewComponent(*Parent, *Actor) : nullptr;
			if (!SourceInstance || !ParentInstance)
			{
				Error = TEXT("Open the Actor Blueprint so Unreal can sample the preview transforms");
				return false;
			}
			const auto& World = SourceInstance->GetComponentTransform();
			Relative = World.GetRelativeTransform(ParentInstance->GetSocketTransform(Socket));
			if (SourceInstance->IsUsingAbsoluteLocation()) Relative->SetLocation(World.GetLocation());
			if (SourceInstance->IsUsingAbsoluteRotation()) Relative->SetRotation(World.GetRotation());
			if (SourceInstance->IsUsingAbsoluteScale()) Relative->SetScale3D(World.GetScale3D());
		}
		auto* Node = Component->Node;
		Script.Modify();
		Node->Modify();
		if (bChangingParent)
		{
			Script.RemoveNode(Node, false);
			if (Parent->Node && !Parent->bInherited)
				Parent->Node->AddChildNode(Node);
			else
			{
				Script.AddNode(Node);
				if (Parent->Node) Node->SetParent(Parent->Node);
				else Node->SetParent(ParentTemplate);
			}
		}
		Node->AttachToName = Socket;
		if (Relative)
		{
			Template->SetFlags(RF_Transactional);
			Template->Modify();
			Template->SetRelativeTransform_Direct(*Relative);
		}
		return true;
	}

	bool EditClass(UBlueprint& Blueprint, const FJsonObject& Params, const FString& Action, FJsonObject& Result, FString& Error)
	{
		if (Action == TEXT("reparent"))
		{
			auto* Parent = ResolveBlueprintClass(FieldString(Params, TEXT("parentClass")));
			UClass* Before = Blueprint.ParentClass;
			if (!Parent || !Before || !Blueprint.GeneratedClass || Parent->IsChildOf(Blueprint.GeneratedClass)
				|| !FKismetEditorUtilities::CanCreateBlueprintOfClass(Parent)
				|| Before->IsChildOf(AActor::StaticClass()) != Parent->IsChildOf(AActor::StaticClass()))
			{
				Error = TEXT("Provide a compatible Blueprint parent outside this class's descendants");
				return false;
			}
			if (Parent == Before) return true;
			TArray<TSharedPtr<FJsonValue>> Lost;
			for (TFieldIterator<FProperty> It(Before); It; ++It)
			{
				if (!Parent->FindPropertyByName(It->GetFName())) Lost.Add(MakeShared<FJsonValueString>(It->GetName()));
			}
			for (TFieldIterator<UFunction> It(Before); It; ++It)
			{
				if (!Parent->FindFunctionByName(It->GetFName())) Lost.Add(MakeShared<FJsonValueString>(It->GetName()));
			}
			Result.SetArrayField(TEXT("membersMissingOnNewParent"), Lost);
			bool bAllowLoss = false;
			Params.TryGetBoolField(TEXT("allowLoss"), bAllowLoss);
			if (!Parent->IsChildOf(Before) && !bAllowLoss)
			{
				Error = TEXT("The new parent is outside the current hierarchy. Review lost members and set allowLoss to proceed");
				return false;
			}
			if (USimpleConstructionScript* SCS = Blueprint.SimpleConstructionScript)
			{
				SCS->Modify();
				for (auto* Node : SCS->GetAllNodes())
				{
					if (Node) Node->Modify();
				}
			}
			Blueprint.ParentClass = Parent;
			if (auto* Generated = Cast<UBlueprintGeneratedClass>(Blueprint.GeneratedClass))
			{
				Generated->PrepareToConformSparseClassData(Parent->GetSparseClassDataStruct());
			}
			FKismetEditorUtilities::ConformBlueprintFlagsAndComponents(&Blueprint);
			FBlueprintEditorUtils::ConformImplementedEvents(&Blueprint);
			FBlueprintEditorUtils::ConformCallsToParentFunctions(&Blueprint);
			FBlueprintEditorUtils::ConformImplementedInterfaces(&Blueprint);
			FBlueprintEditorUtils::RefreshAllNodes(&Blueprint);
			return true;
		}

		const auto* Interface = ResolveBlueprintClass(FieldString(Params, TEXT("interface")));
		if (!Interface || !Interface->HasAnyClassFlags(CLASS_Interface))
		{
			Error = TEXT("Provide a Blueprint or native interface class path");
			return false;
		}
		const auto Direct = Blueprint.ImplementedInterfaces.IndexOfByPredicate(
			[Interface](const FBPInterfaceDescription& Entry) { return Entry.Interface == Interface; });
		if (Action == TEXT("add-interface"))
		{
			if (Direct != INDEX_NONE || (Blueprint.ParentClass && Blueprint.ParentClass->ImplementsInterface(Interface))) return true;
			if (FBlueprintEditorUtils::ImplementNewInterface(&Blueprint, Interface->GetClassPathName())) return true;
			Error = TEXT("Unreal refused the interface or found conflicting member names");
			return false;
		}
		if (Direct == INDEX_NONE)
		{
			Error = TEXT("This Blueprint does not directly implement that interface");
			return false;
		}
		if (Action == TEXT("implement-interface"))
		{
			FBlueprintEditorUtils::ConformImplementedInterfaces(&Blueprint);
			const FName Member(*FieldString(Params, TEXT("member")));
			auto* Graph = FBlueprintEditorUtils::FindEventGraph(&Blueprint);
			TArray<TSharedPtr<FJsonValue>> Members;
			for (TFieldIterator<UFunction> It(Interface, EFieldIteratorFlags::ExcludeSuper); It; ++It)
			{
				if (!Member.IsNone() && Member != It->GetFName()) continue;
				const FName Name = It->GetFName();
				if (UEdGraphSchema_K2::FunctionCanBePlacedAsEvent(*It))
				{
					if (!Graph)
					{
						Error = TEXT("This Blueprint has no event graph for the interface event");
						return false;
					}
					if (!FBlueprintEditorUtils::FindOverrideForFunction(&Blueprint, Interface, Name))
					{
						Graph->Modify();
						const FVector2D Place = Graph->GetGoodPlaceForNewNode();
						FGraphNodeCreator<UK2Node_Event> Creator(*Graph);
						auto* Event = Creator.CreateNode();
						Event->EventReference.SetExternalMember(Name, const_cast<UClass*>(Interface));
						Event->bOverrideFunction = true;
						Event->NodePosX = static_cast<int32>(Place.X);
						Event->NodePosY = static_cast<int32>(Place.Y);
						Creator.Finalize();
					}
				}
				Members.Add(MakeShared<FJsonValueString>(Name.ToString()));
			}
			if (Members.IsEmpty() && !Member.IsNone())
			{
				Error = TEXT("Interface member was not found");
				return false;
			}
			Result.SetArrayField(TEXT("members"), Members);
			return true;
		}
		bool bPreserve = true;
		Params.TryGetBoolField(TEXT("preserveFunctions"), bPreserve);
		FBlueprintEditorUtils::RemoveInterface(&Blueprint, Interface->GetClassPathName(), bPreserve);
		return true;
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleBlueprintStructure(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Action, Error;
	if (!Params || !Params->TryGetStringField(TEXT("path"), Path) || !Params->TryGetStringField(TEXT("action"), Action))
		return MCPResponse::Error(TEXT("invalid_blueprint_structure: provide a path and an action"));
	auto* Blueprint = LoadBlueprintByPath(Path, Error);
	if (!Blueprint) return MCPResponse::Error(Error);
	const auto Before = DescribeStructure(*Blueprint);
	if (Action == TEXT("inspect")) return MCPResponse::Ok(Before);

	const bool bComponent = Action == TEXT("move-component") || Action == TEXT("set-component-root")
		|| Action == TEXT("override-component") || Action == TEXT("reset-component");
	if (!bComponent && Action != TEXT("reparent") && Action != TEXT("add-interface")
		&& Action != TEXT("remove-interface") && Action != TEXT("implement-interface"))
		return MCPResponse::Error(TEXT("invalid_structure_action"));

	const auto Result = MakeShared<FJsonObject>();
	Result->SetObjectField(TEXT("before"), Before);
	FMCPBlueprintEdit Edit;
	if (!Edit.Begin(NSLOCTEXT("K2Workbench", "BlueprintStructure", "MCP: Edit Blueprint Structure")))
		return MCPResponse::Error(TEXT("blueprint_not_editable: finish PIE and other transactions first"));
	Edit.Modify(*Blueprint);
	const bool bEdited = bComponent ? EditComponent(*Blueprint, *Params, Action, Error) : EditClass(*Blueprint, *Params, Action, *Result, Error);
	if (bEdited)
	{
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
		FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave | EBlueprintCompileOptions::SkipGarbageCollection);
		Result->SetObjectField(TEXT("after"), DescribeStructure(*Blueprint));
		if (Blueprint->Status == BS_Error) Error = TEXT("Blueprint failed to compile after the change");
	}
	bool bPreview = true;
	Params->TryGetBoolField(TEXT("preview"), bPreview);
	if (bPreview || !Error.IsEmpty())
	{
		const bool bRestored = Edit.RollBack();
		Result->SetBoolField(TEXT("rolledBack"), bRestored);
		if (!bRestored || !Error.IsEmpty())
			return MCPResponse::Fail(Result, TEXT("blueprint_structure_failed"), Error);
	}
	else
	{
		Edit.Commit();
	}
	Result->SetBoolField(TEXT("saved"), false);
	return MCPResponse::Ok(Result);
}
