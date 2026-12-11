#include "MCPCommandHandler.h"

#include "MCPResponse.h"
#include "MCPWidgetGuids.h"

#include "Animation/WidgetAnimation.h"
#include "Blueprint/WidgetTree.h"
#include "Components/CanvasPanelSlot.h"
#include "Components/PanelWidget.h"
#include "Dom/JsonObject.h"
#include "DiffUtils.h"
#include "EdGraph/EdGraph.h"
#include "Editor.h"
#include "Editor/Transactor.h"
#include "HAL/FileManager.h"
#include "K2Node_ComponentBoundEvent.h"
#include "K2Node_Variable.h"
#include "Kismet2/Kismet2NameValidators.h"
#include "Misc/PackagePath.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Blueprint/WidgetNavigation.h"
#include "MovieScenePossessable.h"
#include "UObject/UObjectHash.h"
#include "UObject/UnrealType.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "MovieScene.h"
#include "ScopedTransaction.h"
#include "WidgetBlueprint.h"
#include "WidgetBlueprintEditorUtils.h"

namespace
{
	UWidget* FindDesignerWidget(const UWidgetTree& Tree, const FString& Name)
	{
		UWidget* Widget = Tree.FindWidget(FName(*Name));
		return Widget && Widget->GetOuter() == &Tree ? Widget : nullptr;
	}

	void ModifyDesignerObject(UObject* Object)
	{
		if (Object)
		{
			Object->SetFlags(RF_Transactional);
			Object->Modify();
		}
	}

	struct FDesignerNamedSlot
	{
		UObject* Host = nullptr;
		FName Name;

		INamedSlotInterface* GetInterface() const
		{
			return Cast<INamedSlotInterface>(Host);
		}
	};

	FDesignerNamedSlot FindDesignerNamedSlot(UWidgetTree& Tree, UWidget& Widget)
	{
		if (Widget.GetParent() || Tree.RootWidget == &Widget)
		{
			return {};
		}
		auto Host = FWidgetBlueprintEditorUtils::FindNamedSlotHostForContent(&Widget, &Tree);
		if (Host)
		{
			TArray<FName> Names;
			Host->GetSlotNames(Names);
			for (FName Name : Names)
			{
				if (Host->GetContentForSlot(Name) == &Widget)
				{
					return {Host.GetObject(), Name};
				}
			}
		}
		return {};
	}

	bool IsWidgetDesignerEditable(const UWidgetBlueprint& Blueprint)
	{
		return GEditor && !GEditor->PlayWorld && GEditor->CanTransact() && !Blueprint.bBeingCompiled;
	}

	bool TargetsDeletedWidget(const FWidgetAnimationBinding& Binding, const TSet<FName>& Names)
	{
		return !Binding.bIsRootWidget && Names.Contains(Binding.WidgetName);
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleMoveWidget(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, WidgetName, ParentName, SlotName;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path)
		|| !Params->TryGetStringField(TEXT("widget"), WidgetName) || WidgetName.IsEmpty())
	{
		return MCPResponse::Error(TEXT("missing_param: path and widget are required"));
	}
	if ((Params->HasField(TEXT("parent")) && (!Params->TryGetStringField(TEXT("parent"), ParentName) || ParentName.IsEmpty()))
		|| (Params->HasField(TEXT("slot")) && (!Params->TryGetStringField(TEXT("slot"), SlotName) || SlotName.IsEmpty())))
	{
		return MCPResponse::Error(TEXT("invalid_destination: parent and slot must be nonempty names"));
	}
	double RequestedIndex = 0;
	const bool bIndex = Params->HasField(TEXT("index"));
	if (bIndex && (!Params->TryGetNumberField(TEXT("index"), RequestedIndex) || !FMath::IsFinite(RequestedIndex)
		|| RequestedIndex < 0 || RequestedIndex > MAX_int32 || RequestedIndex != FMath::FloorToDouble(RequestedIndex)))
	{
		return MCPResponse::Error(TEXT("invalid_index: expected a nonnegative integer"));
	}
	FVector2D Position = FVector2D::ZeroVector;
	const bool bPosition = Params->HasField(TEXT("position"));
	if (bPosition)
	{
		const TSharedPtr<FJsonObject>* XY = nullptr;
		if (!Params->TryGetObjectField(TEXT("position"), XY) || !(*XY)->TryGetNumberField(TEXT("x"), Position.X)
			|| !(*XY)->TryGetNumberField(TEXT("y"), Position.Y) || !FMath::IsFinite(Position.X) || !FMath::IsFinite(Position.Y)
			|| FMath::Abs(Position.X) > MAX_flt || FMath::Abs(Position.Y) > MAX_flt)
		{
			return MCPResponse::Error(TEXT("invalid_position: expected finite x and y Canvas coordinates"));
		}
		Position = FVector2D(static_cast<float>(Position.X), static_cast<float>(Position.Y));
	}
	if (ParentName.IsEmpty() && SlotName.IsEmpty() && !bIndex && !bPosition)
	{
		return MCPResponse::Error(TEXT("missing_destination: provide parent, slot, index or position"));
	}

	FString Error;
	UWidgetBlueprint* Blueprint = LoadWidgetBlueprint(Path, Error);
	if (!Blueprint)
	{
		return MCPResponse::Error(Error);
	}
	if (!IsWidgetDesignerEditable(*Blueprint))
	{
		return MCPResponse::Error(TEXT("designer_not_editable: finish PIE or compilation before editing the widget tree"));
	}
	UWidgetTree& Tree = *Blueprint->WidgetTree;
	UWidget* Widget = FindDesignerWidget(Tree, WidgetName);
	if (!Widget)
	{
		return MCPResponse::Error(TEXT("widget_not_found: ") + WidgetName);
	}
	if (Tree.RootWidget == Widget)
	{
		return MCPResponse::Error(TEXT("root_widget: the root cannot be moved under another widget"));
	}

	UPanelWidget* SourcePanel = Widget->GetParent();
	const FDesignerNamedSlot SourceSlot = FindDesignerNamedSlot(Tree, *Widget);
	UWidget* TargetWidget = ParentName.IsEmpty() ? SourcePanel : FindDesignerWidget(Tree, ParentName);
	if (!ParentName.IsEmpty() && !TargetWidget)
	{
		return MCPResponse::Error(TEXT("parent_not_found: ") + ParentName);
	}
	TArray<UWidget*> Descendants;
	if (TargetWidget && TargetWidget != SourcePanel)
	{
		UWidgetTree::GetChildWidgets(Widget, Descendants);
		if (TargetWidget == Widget || Descendants.Contains(TargetWidget))
		{
			return MCPResponse::Error(TEXT("widget_cycle: the destination cannot be the widget or its descendant"));
		}
	}

	UPanelWidget* TargetPanel = nullptr;
	FDesignerNamedSlot TargetSlot;
	if (!SlotName.IsEmpty())
	{
		TargetSlot = {ParentName.IsEmpty() ? static_cast<UObject*>(&Tree) : TargetWidget, FName(*SlotName)};
		INamedSlotInterface* Host = TargetSlot.GetInterface();
		TArray<FName> Available;
		if (TargetSlot.Host == &Tree)
		{
			Available = Blueprint->GetInheritedAvailableNamedSlots();
		}
		else if (Host)
		{
			Host->GetSlotNames(Available);
		}
		if (!Host || !Available.Contains(TargetSlot.Name))
		{
			return MCPResponse::Error(TEXT("named_slot_not_found: ") + SlotName);
		}
		if (UWidget* Other = Host->GetContentForSlot(TargetSlot.Name); Other && Other != Widget)
		{
			return MCPResponse::Error(TEXT("named_slot_full: ") + SlotName);
		}
	}
	else
	{
		TargetPanel = Cast<UPanelWidget>(TargetWidget);
		if (!TargetPanel)
		{
			return MCPResponse::Error(TEXT("parent_not_a_panel: provide a panel parent or a named slot"));
		}
		if (TargetPanel != SourcePanel && !TargetPanel->CanAddMoreChildren())
		{
			return MCPResponse::Error(TEXT("parent_full: ") + TargetPanel->GetName());
		}
	}

	const int32 OldIndex = SourcePanel ? SourcePanel->GetChildIndex(Widget) : INDEX_NONE;
	const bool bSamePanel = TargetPanel && TargetPanel == SourcePanel;
	const bool bSameSlot = TargetSlot.Host && TargetSlot.Host == SourceSlot.Host && TargetSlot.Name == SourceSlot.Name;
	const int32 LastIndex = TargetPanel ? TargetPanel->GetChildrenCount() - (bSamePanel ? 1 : 0) : INDEX_NONE;
	const int32 Index = bIndex ? static_cast<int32>(RequestedIndex) : bSamePanel ? OldIndex : LastIndex;
	if (bIndex && (!TargetPanel || Index > LastIndex))
	{
		return MCPResponse::Error(TEXT("invalid_index: index must address a position in the final panel child order"));
	}
	if (bPosition && (!TargetPanel || !TargetPanel->GetSlotClass()->IsChildOf(UCanvasPanelSlot::StaticClass())))
	{
		return MCPResponse::Error(TEXT("position_requires_canvas: use a CanvasPanel slot"));
	}

	UPanelSlot* OldPanelSlot = Widget->Slot;
	const bool bHierarchyChanged = !bSameSlot && (!bSamePanel || Index != OldIndex);
	const UCanvasPanelSlot* OldCanvasSlot = Cast<UCanvasPanelSlot>(OldPanelSlot);
	const bool bPositionChanged = bPosition && (bHierarchyChanged || !OldCanvasSlot || OldCanvasSlot->GetPosition() != Position);
	const auto IsMovedSlotBinding = [Name = Widget->GetFName()](const FWidgetAnimationBinding& Binding)
	{
		return !Binding.bIsRootWidget && Binding.WidgetName == Name && !Binding.SlotWidgetName.IsNone();
	};
	TArray<UWidgetAnimation*> SlotAnimations;
	if (!bSamePanel && !bSameSlot && OldPanelSlot)
	{
		for (UWidgetAnimation* Animation : Blueprint->Animations)
		{
			if (Animation && Animation->AnimationBindings.ContainsByPredicate(IsMovedSlotBinding))
			{
				if (!TargetPanel || TargetPanel->GetSlotClass() != OldPanelSlot->GetClass())
				{
					return MCPResponse::Error(TEXT("animated_slot: move to a compatible panel or remove the slot animation first"));
				}
				SlotAnimations.Add(Animation);
			}
		}
	}

	if (bHierarchyChanged || bPositionChanged)
	{
		const FScopedTransaction Transaction(NSLOCTEXT("K2Workbench", "MCPMoveWidget", "MCP: Move Widget"));
		if (!MCPWidgetGuids::Prepare(*Blueprint, Error)) return MCPResponse::Error(Error);
		ModifyDesignerObject(Blueprint);
		ModifyDesignerObject(&Tree);
		ModifyDesignerObject(Widget);
		ModifyDesignerObject(OldPanelSlot);
		ModifyDesignerObject(SourcePanel);
		ModifyDesignerObject(SourceSlot.Host);
		if (bHierarchyChanged)
		{
			if (bSamePanel)
			{
				TargetPanel->ShiftChild(Index, Widget);
			}
			else
			{
				if (TargetPanel)
				{
					ModifyDesignerObject(TargetPanel);
					TMap<FName, FString> SlotProperties;
					if (OldPanelSlot)
					{
						FWidgetBlueprintEditorUtils::ExportPropertiesToText(OldPanelSlot, SlotProperties);
					}
					UPanelSlot* NewSlot = TargetPanel->InsertChildAt(Index, Widget);
					if (!NewSlot)
					{
						return MCPResponse::Error(TEXT("move_widget_failed: the target panel refused the widget"));
					}
					FWidgetBlueprintEditorUtils::ImportPropertiesFromText(NewSlot, SlotProperties);
					for (UWidgetAnimation* Animation : SlotAnimations)
					{
						ModifyDesignerObject(Animation);
						for (FWidgetAnimationBinding& Binding : Animation->AnimationBindings)
						{
							if (IsMovedSlotBinding(Binding))
							{
								Binding.SlotWidgetName = NewSlot->GetFName();
							}
						}
					}
				}
				else
				{
					ModifyDesignerObject(TargetSlot.Host);
					Widget->RemoveFromParent();
				}
				if (INamedSlotInterface* OldHost = SourceSlot.GetInterface())
				{
					OldHost->SetContentForSlot(SourceSlot.Name, nullptr);
				}
				if (INamedSlotInterface* NewHost = TargetSlot.GetInterface())
				{
					NewHost->SetContentForSlot(TargetSlot.Name, Widget);
				}
			}
		}
		if (bPositionChanged)
		{
			if (auto* CanvasSlot = Cast<UCanvasPanelSlot>(Widget->Slot))
			{
				CanvasSlot->SetPosition(Position);
			}
		}
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	}

	const UPanelWidget* ActualPanel = Widget->GetParent();
	const FDesignerNamedSlot ActualSlot = FindDesignerNamedSlot(Tree, *Widget);
	if ((TargetPanel && (ActualPanel != TargetPanel || ActualPanel->GetChildIndex(Widget) != Index))
		|| (TargetSlot.Host && (ActualSlot.Host != TargetSlot.Host || ActualSlot.Name != TargetSlot.Name)))
	{
		return MCPResponse::Error(TEXT("move_widget_failed: Designer did not retain the requested destination"));
	}
	const auto Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("widget"), Widget->GetName());
	Result->SetBoolField(TEXT("changed"), bHierarchyChanged || bPositionChanged);
	Result->SetBoolField(TEXT("saved"), false);
	if (ActualPanel)
	{
		Result->SetStringField(TEXT("parent"), ActualPanel->GetName());
		Result->SetNumberField(TEXT("index"), ActualPanel->GetChildIndex(Widget));
		Result->SetStringField(TEXT("slotClass"), Widget->Slot->GetClass()->GetName());
	}
	else if (ActualSlot.Host)
	{
		if (ActualSlot.Host != &Tree)
		{
			Result->SetStringField(TEXT("parent"), ActualSlot.Host->GetName());
		}
		Result->SetStringField(TEXT("slot"), ActualSlot.Name.ToString());
	}
	if (bPosition)
	{
		const auto* CanvasSlot = Cast<UCanvasPanelSlot>(Widget->Slot);
		if (!CanvasSlot || CanvasSlot->GetPosition() != Position)
		{
			return MCPResponse::Error(TEXT("move_widget_failed: Designer did not retain the requested Canvas position"));
		}
		const FVector2D Actual = CanvasSlot->GetPosition();
		const auto Coordinates = MakeShared<FJsonObject>();
		Coordinates->SetNumberField(TEXT("x"), Actual.X);
		Coordinates->SetNumberField(TEXT("y"), Actual.Y);
		Result->SetObjectField(TEXT("position"), Coordinates);
	}
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleRemoveWidget(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, WidgetName;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path)
		|| !Params->TryGetStringField(TEXT("widget"), WidgetName) || WidgetName.IsEmpty())
	{
		return MCPResponse::Error(TEXT("missing_param: path and widget are required"));
	}
	FString Error;
	UWidgetBlueprint* Blueprint = LoadWidgetBlueprint(Path, Error);
	if (!Blueprint)
	{
		return MCPResponse::Error(Error);
	}
	if (!IsWidgetDesignerEditable(*Blueprint))
	{
		return MCPResponse::Error(TEXT("designer_not_editable: finish PIE or compilation before editing the widget tree"));
	}
	UWidgetTree& Tree = *Blueprint->WidgetTree;
	UWidget* Widget = FindDesignerWidget(Tree, WidgetName);
	if (!Widget)
	{
		return MCPResponse::Error(TEXT("widget_not_found: ") + WidgetName);
	}

	TArray<UWidget*> Subtree = {Widget};
	UWidgetTree::GetChildWidgets(Widget, Subtree);
	TSet<FName> RemovedNames;
	for (UWidget* Item : Subtree)
	{
		if (Item->GetOuter() == &Tree)
		{
			RemovedNames.Add(Item->GetFName());
		}
	}
	bool bForce = false;
	Params->TryGetBoolField(TEXT("force"), bForce);
	if (!bForce)
	{
		for (FName Name : RemovedNames)
		{
			if (FBlueprintEditorUtils::IsVariableUsed(Blueprint, Name))
			{
				return MCPResponse::Error(TEXT("widget_in_use: ") + Name.ToString() + TEXT(" has graph references. Set force to remove them."));
			}
		}
	}

	const FScopedTransaction Transaction(NSLOCTEXT("K2Workbench", "MCPRemoveWidget", "MCP: Remove Widget"));
	if (!MCPWidgetGuids::Prepare(*Blueprint, Error)) return MCPResponse::Error(Error);
	ModifyDesignerObject(Blueprint);
	ModifyDesignerObject(&Tree);
	ModifyDesignerObject(Widget->Slot);
	ModifyDesignerObject(FindDesignerNamedSlot(Tree, *Widget).Host);
	Blueprint->Bindings.RemoveAll([&RemovedNames](const FDelegateEditorBinding& Binding)
	{
		return RemovedNames.Contains(FName(*Binding.ObjectName));
	});
	for (UWidgetAnimation* Animation : Blueprint->Animations)
	{
		if (Animation && Animation->AnimationBindings.ContainsByPredicate([&RemovedNames](const FWidgetAnimationBinding& Binding)
		{
			return TargetsDeletedWidget(Binding, RemovedNames);
		}))
		{
			ModifyDesignerObject(Animation);
			UMovieScene* Scene = Animation->GetMovieScene();
			ModifyDesignerObject(Scene);
			Animation->AnimationBindings.RemoveAll([Scene, &RemovedNames](const FWidgetAnimationBinding& Binding)
			{
				if (!TargetsDeletedWidget(Binding, RemovedNames))
				{
					return false;
				}
				if (Scene)
				{
					Scene->RemovePossessable(Binding.AnimationGuid);
				}
				return true;
			});
		}
	}
	FWidgetBlueprintEditorUtils::DeleteWidgets(Blueprint, {Widget}, FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType::DeleteSilently);

	TArray<TSharedPtr<FJsonValue>> Removed;
	for (UWidget* Item : Subtree)
	{
		if (Item->GetOuter() == &Tree)
		{
			return MCPResponse::Error(TEXT("remove_widget_failed: Designer retained a widget in the subtree"));
		}
	}
	for (FName Name : RemovedNames)
	{
		Removed.Add(MakeShared<FJsonValueString>(Name.ToString()));
	}
	const auto Result = MakeShared<FJsonObject>();
	Result->SetArrayField(TEXT("removed"), MoveTemp(Removed));
	Result->SetBoolField(TEXT("saved"), false);
	return MCPResponse::Ok(Result);
}


namespace
{
	TSharedRef<FJsonObject> WidgetProperties(const UObject& Object, const TSet<FName>& Fields)
	{
		const auto Result = MakeShared<FJsonObject>();
		for (TFieldIterator<FProperty> It(Object.GetClass()); It; ++It)
		{
			const FProperty& Property = **It;
			if (Property.HasAnyPropertyFlags(CPF_Deprecated | CPF_Transient)
				|| (Fields.IsEmpty() ? !Property.HasAnyPropertyFlags(CPF_Edit) : !Fields.Contains(Property.GetFName())))
			{
				continue;
			}
			FString Value;
			Property.ExportText_InContainer(0, Value, &Object, nullptr, const_cast<UObject*>(&Object), PPF_ExportsNotFullyQualified);
			Result->SetStringField(Property.GetName(), Value);
		}
		return Result;
	}

	TSharedRef<FJsonObject> NamedSlotContents(const INamedSlotInterface& Host, TArray<FName> Names)
	{
		const auto Result = MakeShared<FJsonObject>();
		for (FName Name : Names)
		{
			Result->SetStringField(Name.ToString(), GetNameSafe(Host.GetContentForSlot(Name)));
		}
		return Result;
	}

	TSharedRef<FJsonObject> DescribeDesignerWidget(UWidgetTree& Tree, UWidget& Widget, const TSet<FName>& Fields,
		const FDesignerNamedSlot& NamedSlot)
	{
		const auto Result = MakeShared<FJsonObject>();
		Result->SetStringField(TEXT("class"), Widget.GetClass()->GetName());
		Result->SetBoolField(TEXT("isVariable"), Widget.bIsVariable);
		if (const auto* Panel = Widget.GetParent())
		{
			Result->SetStringField(TEXT("parent"), Panel->GetName());
			Result->SetNumberField(TEXT("index"), Panel->GetChildIndex(&Widget));
		}
		else if (NamedSlot.Host)
		{
			Result->SetStringField(TEXT("parent"), NamedSlot.Host == &Tree ? FString() : NamedSlot.Host->GetName());
			Result->SetStringField(TEXT("namedSlot"), NamedSlot.Name.ToString());
		}
		Result->SetObjectField(TEXT("properties"), WidgetProperties(Widget, Fields));
		if (Widget.Slot)
		{
			const auto Slot = WidgetProperties(*Widget.Slot, Fields);
			Result->SetStringField(TEXT("slotClass"), Widget.Slot->GetClass()->GetName());
			Result->SetObjectField(TEXT("slotProperties"), Slot);
		}
		if (const auto* SlotHost = Cast<INamedSlotInterface>(&Widget))
		{
			TArray<FName> Names;
			SlotHost->GetSlotNames(Names);
			Result->SetObjectField(TEXT("namedSlots"), NamedSlotContents(*SlotHost, MoveTemp(Names)));
		}
		return Result;
	}

	TSharedRef<FJsonObject> CaptureDesignerTree(UWidgetBlueprint& Blueprint)
	{
		UWidgetTree& Tree = *Blueprint.WidgetTree;
		TMap<UWidget*, FDesignerNamedSlot> NamedSlots;
		auto RememberSlots = [&NamedSlots](UObject& HostObject, INamedSlotInterface& Host)
		{
			TArray<FName> Names;
			Host.GetSlotNames(Names);
			for (FName Name : Names)
			{
				if (auto* Widget = Host.GetContentForSlot(Name))
				{
					NamedSlots.Add(Widget, {&HostObject, Name});
				}
			}
		};
		RememberSlots(Tree, Tree);
		TArray<UWidget*> Widgets;
		Tree.ForEachWidget([&](UWidget* Widget)
		{
			if (Widget->GetOuter() == &Tree)
			{
				Widgets.AddUnique(Widget);
				if (auto* Host = Cast<INamedSlotInterface>(Widget))
				{
					RememberSlots(*Widget, *Host);
				}
			}
		});
		const auto Result = MakeShared<FJsonObject>();
		for (UWidget* Widget : Widgets)
		{
			Result->SetObjectField(Widget->GetName(), DescribeDesignerWidget(Tree, *Widget, {}, NamedSlots.FindRef(Widget)));
		}
		return Result;
	}

	TSharedRef<FJsonObject> DescribeChangedFields(const FJsonObject& Before, const FJsonObject& After, bool bExpandObjects)
	{
		const auto Changes = MakeShared<FJsonObject>();
		TSet<FString> Names;
		for (const auto& Entry : Before.Values) Names.Add(FString(Entry.Key.Len(), *Entry.Key));
		for (const auto& Entry : After.Values) Names.Add(FString(Entry.Key.Len(), *Entry.Key));
		for (const FString& Name : Names)
		{
			const auto Old = Before.TryGetField(Name);
			const auto New = After.TryGetField(Name);
			if (Old && New && *Old == *New) continue;
			if (bExpandObjects && Old && New && Old->Type == EJson::Object && New->Type == EJson::Object)
			{
				Changes->SetObjectField(Name, DescribeChangedFields(*Old->AsObject(), *New->AsObject(), false));
			}
			else
			{
				const auto Pair = MakeShared<FJsonObject>();
				if (Old) Pair->SetField(TEXT("before"), Old);
				if (New) Pair->SetField(TEXT("after"), New);
				Changes->SetObjectField(Name, Pair);
			}
		}
		return Changes;
	}

	TArray<TSharedPtr<FJsonValue>> DescribeDesignerChanges(const FJsonObject& Before, const FJsonObject& After)
	{
		TArray<TSharedPtr<FJsonValue>> Changes;
		auto Add = [&Changes](const FString& Name, const TCHAR* Kind, const TSharedPtr<FJsonValue>& Old, const TSharedPtr<FJsonValue>& New)
		{
			const auto Item = MakeShared<FJsonObject>();
			Item->SetStringField(TEXT("widget"), Name);
			Item->SetStringField(TEXT("change"), Kind);
			if (Old && New)
			{
				Item->SetObjectField(TEXT("fields"), DescribeChangedFields(*Old->AsObject(), *New->AsObject(), true));
			}
			else
			{
				const auto& Widget = Old ? Old : New;
				Item->SetStringField(TEXT("class"), Widget->AsObject()->GetStringField(TEXT("class")));
				FString Parent;
				if (Widget->AsObject()->TryGetStringField(TEXT("parent"), Parent))
				{
					Item->SetStringField(TEXT("parent"), Parent);
				}
			}
			Changes.Add(MakeShared<FJsonValueObject>(Item));
		};
		TArray<FString> Names;
		for (const auto& Entry : Before.Values) Names.Emplace(Entry.Key.Len(), *Entry.Key);
		for (const auto& Entry : After.Values) Names.AddUnique(FString(Entry.Key.Len(), *Entry.Key));
		Names.Sort();
		for (const FString& Name : Names)
		{
			const auto Old = Before.TryGetField(Name);
			const auto New = After.TryGetField(Name);
			if (Old && New && *Old == *New) continue;
			Add(Name, !Old ? TEXT("added") : !New ? TEXT("removed") : TEXT("changed"), Old, New);
		}
		return Changes;
	}

	bool ReservedDesignerName(UWidgetBlueprint& Blueprint, const FString& Name)
	{
		if (Name.IsEmpty() || Name.Len() >= NAME_SIZE || !FName::IsValidXName(Name, INVALID_OBJECTNAME_CHARACTERS))
		{
			return true;
		}
		const FName WidgetName(*Name);
		FKismetNameValidator Validator(&Blueprint);
		return WidgetName.IsNone() || Validator.IsValid(WidgetName) != EValidatorResult::Ok
			|| StaticFindObjectFast(UObject::StaticClass(), Blueprint.WidgetTree, WidgetName);
	}

	void ModifyDesignerGraphs(UWidgetBlueprint& Blueprint)
	{
		TArray<UEdGraph*> Graphs;
		Blueprint.GetAllGraphs(Graphs);
		for (UEdGraph* Graph : Graphs)
		{
			for (UEdGraphNode* Node : Graph->Nodes)
			{
				if (Node->IsA<UK2Node_Variable>() || Node->IsA<UK2Node_ComponentBoundEvent>())
				{
					ModifyDesignerObject(Node);
				}
			}
		}
	}

	bool RenameDesignerWidget(UWidgetBlueprint& Blueprint, UWidget& Widget, const FString& NewName, FString& Error)
	{
		const FName Old = Widget.GetFName();
		if (Widget.GetName().Equals(NewName, ESearchCase::CaseSensitive))
		{
			return true;
		}
		if (ReservedDesignerName(Blueprint, NewName))
		{
			Error = TEXT("widget_name_unavailable: ") + NewName;
			return false;
		}
		const FName New(*NewName);
		if (Blueprint.ParentClass && Blueprint.ParentClass->FindPropertyByName(Old))
		{
			Error = TEXT("inherited_widget_variable: the widget name is supplied by its parent class");
			return false;
		}
		ModifyDesignerObject(&Blueprint);
		ModifyDesignerObject(&Widget);
		ModifyDesignerGraphs(Blueprint);
		if (!Widget.Rename(*NewName, nullptr, REN_DontCreateRedirectors))
		{
			Error = TEXT("widget_rename_failed: ") + NewName;
			return false;
		}
		Widget.SetDisplayLabel(NewName);
		if (!Blueprint.WidgetVariableNameToGuidMap.Contains(Old))
		{
			Blueprint.OnVariableAdded(Old);
		}
		Blueprint.OnVariableRenamed(Old, New);
		FWidgetBlueprintEditorUtils::ReplaceDesiredFocus(&Blueprint, Old, New);
		for (FDelegateEditorBinding& Binding : Blueprint.Bindings)
		{
			if (FName(*Binding.ObjectName) == Old)
			{
				Binding.ObjectName = NewName;
			}
		}
		for (UWidgetAnimation* Animation : Blueprint.Animations)
		{
			if (!Animation) continue;
			for (FWidgetAnimationBinding& Binding : Animation->AnimationBindings)
			{
				if (Binding.bIsRootWidget || Binding.WidgetName != Old) continue;
				ModifyDesignerObject(Animation);
				Binding.WidgetName = New;
				if (UMovieScene* Scene = Animation->GetMovieScene(); Scene && Binding.SlotWidgetName.IsNone())
				{
					if (auto* Possessable = Scene->FindPossessable(Binding.AnimationGuid))
					{
						ModifyDesignerObject(Scene);
						Possessable->SetName(NewName);
					}
				}
			}
		}
		Blueprint.WidgetTree->ForEachWidget([&](UWidget* Item)
		{
			if (Item->Navigation && Item->GetOuter() == Blueprint.WidgetTree)
			{
				ModifyDesignerObject(Item->Navigation);
				Item->Navigation->TryToRenameBinding(Old, New);
			}
		});
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Blueprint);
		FBlueprintEditorUtils::ReplaceVariableReferences(&Blueprint, Old, New);
		return true;
	}

	bool DuplicateDesignerWidget(UWidgetBlueprint& Blueprint, UWidget& Widget, UPanelWidget& Destination,
		const FString& Name, FString& Error)
	{
		TArray<UWidget*> Source = {&Widget};
		UWidgetTree::GetChildWidgets(&Widget, Source);
		Source.RemoveAll([&Blueprint](const UWidget* Item) { return Item->GetOuter() != Blueprint.WidgetTree; });
		FString Clipboard;
		FWidgetBlueprintEditorUtils::ExportWidgetsToText(Source, Clipboard);
		ModifyDesignerObject(&Blueprint);
		ModifyDesignerObject(Blueprint.WidgetTree);
		ModifyDesignerObject(&Destination);
		TSet<UWidget*> Imported;
		TMap<FName, UWidgetSlotPair*> SlotData;
		FWidgetBlueprintEditorUtils::ImportWidgetsFromText(&Blueprint, Clipboard, Imported, SlotData);
		TSet<UWidget*> Roots = Imported;
		for (UWidget* Item : Imported)
		{
			if (const auto* Panel = Cast<UPanelWidget>(Item))
			{
				for (UWidget* Child : Panel->GetAllChildren()) Roots.Remove(Child);
			}
			if (const auto* Host = Cast<INamedSlotInterface>(Item))
			{
				TArray<FName> NamedSlots;
				Host->GetSlotNames(NamedSlots);
				for (FName Slot : NamedSlots) Roots.Remove(Host->GetContentForSlot(Slot));
			}
		}
		if (Roots.Num() != 1 || Imported.Num() != Source.Num())
		{
			Error = TEXT("widget_duplicate_failed: the Designer did not import the complete subtree");
			return false;
		}
		UWidget* Copy = *Roots.CreateConstIterator();
		ModifyDesignerObject(Copy);
		if (!Copy->Rename(*Name, nullptr, REN_DontCreateRedirectors) || !Destination.AddChild(Copy, Widget.Slot))
		{
			Error = TEXT("widget_duplicate_failed: could not insert ") + Name;
			return false;
		}
		Copy->SetDisplayLabel(Name);
		for (UWidget* Item : Imported)
		{
			Blueprint.OnVariableAdded(Item->GetFName());
		}
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Blueprint);
		return true;
	}

	bool WrapDesignerWidget(UWidgetBlueprint& Blueprint, UWidget& Widget, UClass& PanelClass, const FString& Name, FString& Error)
	{
		UWidgetTree& Tree = *Blueprint.WidgetTree;
		UPanelWidget* Outer = Widget.GetParent();
		const auto NamedSlot = FindDesignerNamedSlot(Tree, Widget);
		const bool bRoot = Tree.RootWidget == &Widget;
		if (!Outer && !NamedSlot.Host && !bRoot)
		{
			Error = TEXT("widget_wrap_failed: the widget has no Designer location");
			return false;
		}
		if (Outer)
		{
			for (const UWidgetAnimation* Animation : Blueprint.Animations)
			{
				if (Animation && Animation->AnimationBindings.ContainsByPredicate([&Widget](const FWidgetAnimationBinding& Binding)
				{
					return Binding.WidgetName == Widget.GetFName() && !Binding.SlotWidgetName.IsNone();
				}))
				{
					Error = TEXT("animated_slot: remove or move the slot animation before wrapping");
					return false;
				}
			}
		}
		ModifyDesignerObject(&Blueprint);
		ModifyDesignerObject(&Tree);
		ModifyDesignerObject(&Widget);
		ModifyDesignerObject(Outer);
		ModifyDesignerObject(Widget.Slot);
		ModifyDesignerObject(NamedSlot.Host);
		auto* Panel = Tree.ConstructWidget<UPanelWidget>(&PanelClass, FName(*Name));
		const int32 Index = Outer ? Outer->GetChildIndex(&Widget) : INDEX_NONE;
		UPanelSlot* OriginalSlot = Widget.Slot;
		if (!Panel->AddChild(&Widget))
		{
			Error = TEXT("widget_wrap_failed: the new panel refused the widget");
			return false;
		}
		if (Outer)
		{
			if (!Outer->InsertChildAt(Index, Panel, OriginalSlot))
			{
				Error = TEXT("widget_wrap_failed: the owner refused the new panel");
				return false;
			}
		}
		else if (bRoot)
		{
			Tree.RootWidget = Panel;
		}
		else
		{
			NamedSlot.GetInterface()->SetContentForSlot(NamedSlot.Name, Panel);
		}
		Blueprint.OnVariableAdded(Panel->GetFName());
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Blueprint);
		return true;
	}

	UPackage* OpenSavedDesignerCopy(UWidgetBlueprint& Blueprint, FString& File)
	{
		const FString OriginalName = Blueprint.GetOutermost()->GetName();
		const FString CopyName = TEXT("/Temp/K2WidgetVerify/") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
		const FString Source = FPackageName::LongPackageNameToFilename(OriginalName, FPackageName::GetAssetPackageExtension());
		File = FPackageName::LongPackageNameToFilename(CopyName, FPackageName::GetAssetPackageExtension());
		const auto Original = FPackagePath::FromLocalPath(Source);
		const auto Copy = FPackagePath::FromLocalPath(File);
		if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(File), true)
			|| IFileManager::Get().Copy(*File, *Source) != COPY_OK)
		{
			return nullptr;
		}
		return DiffUtils::LoadPackageForDiff(Copy, Original);
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleWidgetInspect(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Name, Error;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path)
		|| !Params->TryGetStringField(TEXT("widget"), Name))
	{
		return MCPResponse::Error(TEXT("missing_param: path and widget are required"));
	}
	auto* Blueprint = LoadWidgetBlueprint(Path, Error);
	if (!Blueprint) return MCPResponse::Error(Error);
	auto& Tree = *Blueprint->WidgetTree;
	auto* Widget = FindDesignerWidget(Tree, Name);
	if (!Widget) return MCPResponse::Error(TEXT("widget_not_found: ") + Name);
	TSet<FName> Fields;
	const TArray<TSharedPtr<FJsonValue>>* Items = nullptr;
	if (Params->TryGetArrayField(TEXT("fields"), Items))
	{
		for (const auto& Item : *Items)
		{
			FString Field;
			if (!Item->TryGetString(Field) || Field.IsEmpty())
			{
				return MCPResponse::Error(TEXT("invalid_fields: expected property names"));
			}
			Fields.Add(FName(*Field));
		}
	}
	const auto Result = DescribeDesignerWidget(Tree, *Widget, Fields, FindDesignerNamedSlot(Tree, *Widget));
	Result->SetStringField(TEXT("widget"), Widget->GetName());
	const auto Slots = NamedSlotContents(Tree, Blueprint->GetInheritedAvailableNamedSlots());
	if (!Slots->Values.IsEmpty())
	{
		Result->SetObjectField(TEXT("inheritedNamedSlots"), Slots);
	}
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleWidgetPatch(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Error, Mode = TEXT("preview");
	const TArray<TSharedPtr<FJsonValue>>* Steps = nullptr;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path)
		|| !Params->TryGetArrayField(TEXT("steps"), Steps) || Steps->IsEmpty() || Steps->Num() > 64)
	{
		return MCPResponse::Error(TEXT("invalid_widget_patch: provide path and 1 to 64 steps"));
	}
	Params->TryGetStringField(TEXT("mode"), Mode);
	const bool bPreview = Mode == TEXT("preview");
	const bool bSave = Mode == TEXT("save");
	if (!bPreview && !bSave && Mode != TEXT("apply"))
	{
		return MCPResponse::Error(TEXT("invalid_mode: use preview, apply or save"));
	}
	auto* Blueprint = LoadWidgetBlueprint(Path, Error);
	if (!Blueprint) return MCPResponse::Error(Error);
	if (!IsWidgetDesignerEditable(*Blueprint) || !GEditor->Trans || GEditor->IsTransactionActive() || GIsTransacting)
	{
		return MCPResponse::Error(TEXT("designer_not_editable: could not start an independent editor transaction"));
	}
	if (!MCPWidgetGuids::Prepare(*Blueprint, Error, false)) return MCPResponse::Error(Error);

	const auto Before = CaptureDesignerTree(*Blueprint);
	const auto BeforeGuids = Blueprint->WidgetVariableNameToGuidMap;
	const bool bWasDirty = Blueprint->GetOutermost()->IsDirty();
	const auto Result = MakeShared<FJsonObject>();
	TSharedPtr<FJsonObject> Capture;
	if (Params->HasField(TEXT("capture")))
	{
		const TArray<TSharedPtr<FJsonValue>>* Sizes = nullptr;
		if (!Params->TryGetArrayField(TEXT("capture"), Sizes))
		{
			return MCPResponse::Error(TEXT("invalid_capture: expected an array of preview sizes"));
		}
		Capture = MakeShared<FJsonObject>();
		Capture->SetStringField(TEXT("path"), Path);
		Capture->SetArrayField(TEXT("sizes"), *Sizes);
		const auto Image = HandleWidgetPreview(Capture);
		if (!Image->GetBoolField(TEXT("ok"))) return Image;
		Result->SetArrayField(TEXT("beforeImages"), Image->GetObjectField(TEXT("result"))->GetArrayField(TEXT("images")));
	}
	Result->SetBoolField(TEXT("saved"), false);
	Result->SetStringField(TEXT("mode"), Mode);
	TUniquePtr<FScopedTransaction> Transaction = MakeUnique<FScopedTransaction>(
		NSLOCTEXT("K2Workbench", "WidgetPatch", "MCP: Edit Designer Widgets"));
	const FGuid TransactionId = GEditor->Trans->GetUndoContext(false).TransactionId;
	if (!TransactionId.IsValid())
	{
		return MCPResponse::Error(TEXT("designer_not_editable: could not record the editor transaction"));
	}
	TArray<UObject*> OriginalObjects;
	GetObjectsWithOuter(Blueprint->WidgetTree, OriginalObjects, false);
	const TSet<UObject*> OriginalSet(OriginalObjects);
	auto Rollback = [&]()
	{
		Transaction.Reset();
		UTransactor* Undo = GEditor->Trans;
		const int32 Index = Undo->FindTransactionIndex(TransactionId);
		if (Index != INDEX_NONE)
		{
			const auto* Record = Undo->GetTransaction(Index);
			if (!Record || Record->HasExpired() || Undo->GetUndoContext().TransactionId != TransactionId
				|| !GEditor->UndoTransaction(false))
			{
				return false;
			}
		}
		if (FJsonValueObject(Before) != FJsonValueObject(CaptureDesignerTree(*Blueprint))
			|| !BeforeGuids.OrderIndependentCompareEqual(Blueprint->WidgetVariableNameToGuidMap))
		{
			return false;
		}

		// Undo removes newly created widgets from the tree. Release the names of detached templates.
		TArray<UObject*> CurrentObjects;
		GetObjectsWithOuter(Blueprint->WidgetTree, CurrentObjects, false);
		for (UObject* Object : CurrentObjects)
		{
			if (auto* Widget = Cast<UWidget>(Object); Widget && !OriginalSet.Contains(Widget)
				&& !Blueprint->WidgetTree->FindWidget(Widget->GetFName()))
			{
				if (!Widget->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional | REN_DoNotDirty))
				{
					return false;
				}
			}
		}
		return Blueprint->GetOutermost()->IsDirty() == bWasDirty;
	};

	for (int32 Index = 0; Index < Steps->Num(); ++Index)
	{
		const TSharedPtr<FJsonObject>* Object = nullptr;
		FString Op;
		if (!(*Steps)[Index]->TryGetObject(Object) || !(*Object)->TryGetStringField(TEXT("op"), Op))
		{
			Error = TEXT("Every step needs an op");
		}
		else
		{
			auto Args = MakeShared<FJsonObject>(**Object);
			Args->SetStringField(TEXT("path"), Path);
			TSharedPtr<FJsonObject> Reply;
			if (Op == TEXT("add")) Reply = HandleAddWidget(Args);
			else if (Op == TEXT("move")) Reply = HandleMoveWidget(Args);
			else if (Op == TEXT("remove")) Reply = HandleRemoveWidget(Args);
			else if (Op == TEXT("set")) Reply = HandleSetWidgetProperty(Args);
			else if (Op == TEXT("rename") || Op == TEXT("duplicate") || Op == TEXT("wrap"))
			{
				FString Name, NewName, Extra;
				Args->TryGetStringField(TEXT("widget"), Name);
				Args->TryGetStringField(TEXT("name"), NewName);
				auto* Widget = Name.IsEmpty() ? nullptr : FindDesignerWidget(*Blueprint->WidgetTree, Name);
				if (!Widget || NewName.IsEmpty())
				{
					Error = TEXT("Provide an existing widget and a name");
				}
				else if (Op == TEXT("rename"))
				{
					RenameDesignerWidget(*Blueprint, *Widget, NewName, Error);
				}
				else if (ReservedDesignerName(*Blueprint, NewName))
				{
					Error = TEXT("widget_name_unavailable: ") + NewName;
				}
				else if (Op == TEXT("duplicate"))
				{
					Args->TryGetStringField(TEXT("parent"), Extra);
					auto* Destination = Extra.IsEmpty() ? Widget->GetParent()
						: Cast<UPanelWidget>(FindDesignerWidget(*Blueprint->WidgetTree, Extra));
					if (!Destination || !Destination->CanAddMoreChildren()) Error = TEXT("Provide a destination panel with room");
					else DuplicateDesignerWidget(*Blueprint, *Widget, *Destination, NewName, Error);
				}
				else
				{
					Args->TryGetStringField(TEXT("widgetClass"), Extra);
					auto* Class = ResolveWidgetClass(Extra, Error);
					if (Class && !Class->IsChildOf<UPanelWidget>()) Error = TEXT("The wrapper must be a panel class");
					else if (Class) WrapDesignerWidget(*Blueprint, *Widget, *Class, NewName, Error);
				}
			}
			else Error = TEXT("Unknown widget patch operation: ") + Op;
			if (Reply && !Reply->GetBoolField(TEXT("ok")))
			{
				Reply->TryGetStringField(TEXT("error"), Error);
				if (Error.IsEmpty()) Error = TEXT("Designer edit failed");
			}
		}
		if (!Error.IsEmpty())
		{
			Result->SetNumberField(TEXT("step"), Index + 1);
			Result->SetBoolField(TEXT("rolledBack"), Rollback());
			return MCPResponse::Fail(Result, TEXT("widget_patch_failed"), Error);
		}
	}

	const auto After = CaptureDesignerTree(*Blueprint);
	Result->SetArrayField(TEXT("changes"), DescribeDesignerChanges(*Before, *After));
	if (Capture)
	{
		const auto Image = HandleWidgetPreview(Capture);
		if (!Image->GetBoolField(TEXT("ok")))
		{
			Result->SetBoolField(TEXT("rolledBack"), Rollback());
			return MCPResponse::Fail(Result, TEXT("widget_preview_failed"), Image->GetStringField(TEXT("error")));
		}
		Result->SetArrayField(TEXT("afterImages"), Image->GetObjectField(TEXT("result"))->GetArrayField(TEXT("images")));
	}
	if (bPreview)
	{
		const bool bRolledBack = Rollback();
		Result->SetBoolField(TEXT("rolledBack"), bRolledBack);
		return bRolledBack ? MCPResponse::Ok(Result)
			: MCPResponse::Fail(Result, TEXT("widget_rollback_failed"), TEXT("Check the open Designer"));
	}
	if (bSave)
	{
		const auto Compile = HandleCompileBlueprint(Params);
		if (!Compile->GetBoolField(TEXT("ok")) || !Compile->GetObjectField(TEXT("result"))->GetBoolField(TEXT("success")))
		{
			Result->SetBoolField(TEXT("rolledBack"), Rollback());
			Result->SetObjectField(TEXT("compile"), Compile);
			return MCPResponse::Fail(Result, TEXT("widget_compile_failed"), FString());
		}
		Transaction.Reset();
		auto Save = HandleSaveAsset(Params);
		if (!Save->GetBoolField(TEXT("ok"))) return Save;
		Result->SetBoolField(TEXT("saved"), true);

		FString File;
		UPackage* Copy = OpenSavedDesignerCopy(*Blueprint, File);
		const auto Saved = Copy ? FindObjectFast<UWidgetBlueprint>(Copy, Blueprint->GetFName()) : nullptr;
		const bool bVerified = Saved && Saved->WidgetTree
			&& FJsonValueObject(CaptureDesignerTree(*Blueprint)) == FJsonValueObject(CaptureDesignerTree(*Saved))
			&& Blueprint->WidgetVariableNameToGuidMap.OrderIndependentCompareEqual(Saved->WidgetVariableNameToGuidMap);
		if (Copy) ResetLoaders(Copy);
		if (!File.IsEmpty()) IFileManager::Get().Delete(*File);
		Result->SetBoolField(TEXT("verified"), bVerified);
		if (!bVerified)
		{
			return MCPResponse::Fail(Result, TEXT("widget_save_verification_failed"), TEXT("Saved package did not match the live Designer"));
		}
	}
	return MCPResponse::Ok(Result);
}
