#include "BlueprintPatch.h"
#include "K2WorkbenchAssetLibrary.h"

#include "BlueprintActionDatabase.h"
#include "BlueprintActionFilter.h"
#include "BlueprintNodeSignature.h"
#include "BlueprintNodeSpawner.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "EdGraphUtilities.h"
#include "Engine/Blueprint.h"
#include "Hash/Blake3.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CreateDelegate.h"
#include "K2Node_IfThenElse.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_Knot.h"
#include "K2Node_Variable.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "MCPGraphPlacement.h"
#include "MCPNodeAddress.h"
#include "Misc/Parse.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

namespace RustUAsset
{
namespace
{
const TMap<FString, TPair<int32, int32>> Arity = {
#define PATCH_OP(Verb, Minimum, Maximum) { TEXT(Verb), { Minimum, Maximum } },
#include "BlueprintPatchOperations.inl"
#undef PATCH_OP
};

bool NameFits(const FString& Name)
{
	return !Name.IsEmpty() && Name.Len() < NAME_SIZE;
}

TMap<FGuid, FName> PastedDelegateNames(const FString& Clipboard)
{
	TMap<FGuid, FName> Names;
	if (!Clipboard.Contains(TEXT("K2Node_CreateDelegate"))) return Names;
	TArray<FString> Lines;
	Clipboard.ParseIntoArrayLines(Lines);
	int32 Depth = 0;
	bool bDelegate = false;
	FGuid Guid;
	FString Handler;
	for (FString& Line : Lines)
	{
		Line.TrimStartAndEndInline();
		if (Line.StartsWith(TEXT("Begin Object")))
		{
			if (Depth++ == 0)
			{
				FString Class;
				bDelegate = FParse::Value(*Line, TEXT("Class="), Class)
					&& Class == TEXT("/Script/BlueprintGraph.K2Node_CreateDelegate");
				Guid.Invalidate();
				Handler.Reset();
			}
		}
		else if (Line.StartsWith(TEXT("End Object")) && Depth > 0)
		{
			if (--Depth == 0 && bDelegate && Guid.IsValid() && NameFits(Handler)) Names.Add(Guid, FName(*Handler));
		}
		else if (Depth == 1 && bDelegate)
		{
			FString Value;
			if (Line.StartsWith(TEXT("NodeGuid=")) && FParse::Value(*Line, TEXT("NodeGuid="), Value)) FGuid::Parse(Value, Guid);
			if (Line.StartsWith(TEXT("SelectedFunctionName="))) FParse::Value(*Line, TEXT("SelectedFunctionName="), Handler);
		}
	}
	return Names;
}

bool MatchesDefault(const UEdGraphPin& Pin, const FString& Expected)
{
	return Pin.LinkedTo.IsEmpty() && Pin.GetDefaultAsString().Equals(Expected, ESearchCase::CaseSensitive);
}

bool IsScalarCallDefault(const UEdGraphPin& Pin)
{
	const FName Category = Pin.PinType.PinCategory;
	return Pin.GetOwningNode()->GetClass() == UK2Node_CallFunction::StaticClass()
		&& Pin.PinId.IsValid() && !Pin.bOrphanedPin && !Pin.ParentPin && Pin.SubPins.IsEmpty()
		&& Pin.PinType.ContainerType == EPinContainerType::None && !Pin.PinType.bIsReference
		&& (Category == UEdGraphSchema_K2::PC_String || Category == UEdGraphSchema_K2::PC_Boolean
			|| Category == UEdGraphSchema_K2::PC_Name || Category == UEdGraphSchema_K2::PC_Real
			|| Category == UEdGraphSchema_K2::PC_Int || Category == UEdGraphSchema_K2::PC_Int64);
}

bool MatchesTitle(const UEdGraphNode& Node, const FString& Title)
{
	return Node.GetNodeTitle(ENodeTitleType::ListView).ToString().TrimStartAndEnd()
		.Equals(Title, ESearchCase::IgnoreCase);
}

bool ParseNeighborEndpoint(const FJsonValue& Value, const FJsonValue* LegacyPin, FNeighborSelector& Neighbor)
{
	const FJsonValue* Pin = LegacyPin;
	const TSharedPtr<FJsonObject>* Object;
	if (Value.Type == EJson::Object && Value.TryGetObject(Object))
	{
		const auto* Node = (*Object)->Values.Find(TEXT("node"));
		const auto* EndpointPin = (*Object)->Values.Find(TEXT("pin"));
		if (LegacyPin || !Node || (*Object)->Values.Num() != (EndpointPin ? 2 : 1)
			|| (*Node)->Type != EJson::String || !(*Node)->TryGetString(Neighbor.Node))
		{
			return false;
		}
		Pin = EndpointPin ? EndpointPin->Get() : nullptr;
	}
	else if (Value.Type != EJson::String || !Value.TryGetString(Neighbor.Node))
	{
		return false;
	}
	Neighbor.Node.TrimStartAndEndInline();
	if (Pin)
	{
		FString PinName;
		if (Pin->Type != EJson::String || !Pin->TryGetString(PinName) || !NameFits(PinName))
		{
			return false;
		}
		Neighbor.Pin = FName(*PinName);
		if (Neighbor.Pin.IsNone())
		{
			return false;
		}
	}
	return !Neighbor.Node.IsEmpty();
}

bool ParseNeighbors(const FJsonValue& Value, TArray<FNeighborSelector, TInlineAllocator<2>>& Neighbors, FString& Error)
{
	const auto& Fields = Value.AsObject()->Values;
	const auto* From = Fields.Find(TEXT("from"));
	const auto* To = Fields.Find(TEXT("to"));
	const auto* Pin = Fields.Find(TEXT("pin"));
	if ((!From && !To) || (From && To && Pin)
		|| Fields.Num() != int32(From != nullptr) + int32(To != nullptr) + int32(Pin != nullptr))
	{
		Error = TEXT("Provide from or to (or both). Use an endpoint object for pin names when specifying both.");
		return false;
	}
	for (const bool bFrom : { true, false })
	{
		if (const auto* Endpoint = bFrom ? From : To)
		{
			auto& Neighbor = Neighbors.AddDefaulted_GetRef();
			Neighbor.LocalDirection = bFrom ? EGPD_Input : EGPD_Output;
			if (!ParseNeighborEndpoint(**Endpoint, Pin ? Pin->Get() : nullptr, Neighbor))
			{
				Error = TEXT("Each neighbor needs a node name, with an optional pin name.");
				return false;
			}
		}
	}
	return true;
}

bool HasNeighbor(const UEdGraphNode& Node, const FNeighborSelector& Neighbor, const UEdGraphNode* NamedNeighbor)
{
	TArray<const UEdGraphPin*, TInlineAllocator<8>> Pending;
	TSet<const UEdGraphPin*, DefaultKeyFuncs<const UEdGraphPin*>, TInlineSetAllocator<8>> VisitedKnots;
	for (const UEdGraphPin* Pin : Node.Pins)
	{
		if (Pin && Pin->Direction == Neighbor.LocalDirection && !Pin->bOrphanedPin && !Pin->LinkedTo.IsEmpty())
		{
			Pending.Add(Pin);
		}
	}
	while (!Pending.IsEmpty())
	{
		const auto* Local = Pending.Pop(EAllowShrinking::No);
		for (const UEdGraphPin* Linked : Local->LinkedTo)
		{
			if (!Linked || Linked->bOrphanedPin || Linked->Direction == Local->Direction)
			{
				continue;
			}
			const UEdGraphNode* Other = Linked->GetOwningNodeUnchecked();
			if (!Other || Other == &Node || Other->GetGraph() != Node.GetGraph())
			{
				continue;
			}
			if ((Neighbor.Pin.IsNone() || Linked->PinName == Neighbor.Pin)
				&& (NamedNeighbor ? Other == NamedNeighbor : MatchesTitle(*Other, Neighbor.Node)))
			{
				return true;
			}
			if (const auto* Knot = Cast<UK2Node_Knot>(Other))
			{
				const auto* PassThrough = Knot->GetPassThroughPin(Linked);
				if (PassThrough && PassThrough->Direction == Local->Direction && !PassThrough->bOrphanedPin
					&& !VisitedKnots.Contains(PassThrough))
				{
					VisitedKnots.Add(PassThrough);
					Pending.Add(PassThrough);
				}
			}
		}
	}
	return false;
}

bool ParsePasteAliases(const FJsonValue& Value, TMap<FString, FGuid>& Aliases, FString& Error)
{
	if (Value.Type == EJson::String)
	{
		Aliases.Add(Value.AsString(), FGuid());
		return true;
	}
	const TSharedPtr<FJsonObject>* AliasObject;
	if (!Value.TryGetObject(AliasObject) || (*AliasObject)->Values.IsEmpty())
	{
		Error = TEXT("paste expects a node alias or a non-empty object mapping aliases to clipboard NodeGuids");
		return false;
	}
	for (const auto& Entry : (*AliasObject)->Values)
	{
		FString Alias(Entry.Key.Len(), *Entry.Key);
		FGuid Guid;
		if (Entry.Value->Type != EJson::String || !FGuid::Parse(Entry.Value->AsString(), Guid) || !Guid.IsValid())
		{
			Error = TEXT("Invalid clipboard NodeGuid for alias: ") + Alias;
			return false;
		}
		Aliases.Add(MoveTemp(Alias), Guid);
	}
	return true;
}

constexpr int32 AppendGap = 48;

const UBlueprintNodeSpawner* FindNodeAction(UEdGraph& Graph, const FString& ClassPath,
	const FString& Selector, FString& Error)
{
	const auto* NodeClass = LoadClass<UK2Node>(nullptr, *ClassPath, nullptr, LOAD_NoWarn);
	if (!NodeClass || NodeClass->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists))
	{
		Error = TEXT("Could not load a concrete K2 node class: ") + ClassPath;
		return nullptr;
	}

	FBlueprintActionFilter Filter;
	Filter.Context.Graphs.Add(&Graph);
	Filter.Context.Blueprints.Add(FBlueprintEditorUtils::FindBlueprintForGraph(&Graph));
	const auto& Registry = FBlueprintActionDatabase::Get().GetAllActions();
	TSet<const UBlueprintNodeSpawner*> Candidates;
	for (const auto& Entry : Registry)
	{
		const auto* Owner = Entry.Key.ResolveObjectPtr();
		if (!Owner)
		{
			continue;
		}
		for (const UBlueprintNodeSpawner* Spawner : Entry.Value)
		{
			if (Spawner->NodeClass.Get() != NodeClass || Candidates.Contains(Spawner))
			{
				continue;
			}
			FBlueprintActionInfo Action(Owner, Spawner);
			if (!Filter.IsFiltered(Action))
			{
				Candidates.Add(Spawner);
			}
		}
	}
	if (Candidates.IsEmpty())
	{
		Error = TEXT("No registered action for this K2 node in the target graph: ") + ClassPath;
		return nullptr;
	}
	if (Selector.IsEmpty() && Candidates.Num() == 1)
	{
		return *Candidates.CreateConstIterator();
	}

	const UBlueprintNodeSpawner* Selected = nullptr;
	int32 Matches = 0;
	TArray<FString> Choices;
	for (const UBlueprintNodeSpawner* Spawner : Candidates)
	{
		const FString Title = Spawner->GetUiSpec(Filter.Context, {}).MenuName.ToString();
		const FString Signature = Spawner->GetSpawnerSignature().ToString();
		if (!Selector.IsEmpty() && (Selector == Title || Selector == Signature))
		{
			Selected = Spawner;
			++Matches;
		}
		Choices.AddUnique(Title + (Signature.IsEmpty() ? FString() : TEXT(" [") + Signature + TEXT("]")));
	}
	if (Matches == 1)
	{
		return Selected;
	}
	Choices.Sort();
	Error = (Matches > 1 || Selector.IsEmpty()
		? TEXT("Ambiguous K2 node action for ") : TEXT("No K2 node action matching ") + Selector + TEXT(" for "))
		+ ClassPath + TEXT(". Choose an action title or signature: ") + FString::Join(Choices, TEXT("; "));
	return nullptr;
}
}

bool ParsePatch(const FString& Json, TArray<FGraphPatch>& Graphs, FString& Error)
{
	TArray<TSharedPtr<FJsonValue>> Rows;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Rows) || Rows.IsEmpty())
	{
		Error = TEXT("Expected a non-empty array of [graph, operations] rows");
		return false;
	}
	for (const auto& Row : Rows)
	{
		const TArray<TSharedPtr<FJsonValue>>* Columns;
		const TArray<TSharedPtr<FJsonValue>>* Operations;
		FString Name;
		if (!Row->TryGetArray(Columns) || Columns->Num() != 2 || !(*Columns)[0]->TryGetString(Name)
			|| !NameFits(Name) || FName(*Name).IsNone() || !(*Columns)[1]->TryGetArray(Operations)
			|| Operations->IsEmpty())
		{
			Error = TEXT("Each graph row needs a graph name and a non-empty operations array");
			return false;
		}

		FGraphPatch& Graph = Graphs.AddDefaulted_GetRef();
		Graph.Name = FName(*Name);
		Graph.Address = Name;
		for (const auto& Item : *Operations)
		{
			const TArray<TSharedPtr<FJsonValue>>* Values;
			FString Verb;
			if (!Item->TryGetArray(Values) || Values->IsEmpty() || !(*Values)[0]->TryGetString(Verb))
			{
				Error = Name + TEXT(": expected an operation array beginning with a verb");
				return false;
			}
			const auto* Range = Arity.Find(Verb);
			if (!Range || Values->Num() < Range->Key || Values->Num() > Range->Value)
			{
				Error = Name + TEXT(": unknown operation or wrong argument count: ") + Verb;
				return false;
			}
			FOperation& Operation = Graph.Operations.AddDefaulted_GetRef();
			const bool bHasPasteAliases = Verb == TEXT("paste") && Values->Num() == 3;
			const bool bHasNeighbor = Verb == TEXT("=") && Values->Num() == 4 && Values->Last()->Type == EJson::Object;
			const bool bHasPinRemap = Verb == TEXT("replace-node") && Values->Num() == 4;
			const int32 TokenCount = Values->Num() - (bHasPasteAliases || bHasNeighbor || bHasPinRemap ? 1 : 0);
			for (int32 Index = 0; Index < TokenCount; ++Index)
			{
				const auto& Value = (*Values)[Index];
				FString Token;
				if (Verb == TEXT("variable-meta") && Index == 3 && Value->Type == EJson::Boolean)
				{
					Token = Value->AsBool() ? TEXT("true") : TEXT("false");
				}
				else if (Verb == TEXT("variable-meta") && Index == 3 && Value->Type == EJson::Number)
				{
					Token = FString::Printf(TEXT("%.15g"), Value->AsNumber());
				}
				else if (Value->Type != EJson::String || !Value->TryGetString(Token))
				{
					Error = Name + TEXT(": operation arguments must be strings: ") + Verb;
					return false;
				}
				Operation.Tokens.Add(MoveTemp(Token));
			}
			if (bHasPasteAliases && !ParsePasteAliases(*Values->Last(), Operation.PasteAliases, Error))
			{
				Error = Name + TEXT(": ") + Error;
				return false;
			}
			if (bHasPinRemap)
			{
				const TSharedPtr<FJsonObject>* Remap = nullptr;
				if (!Values->Last()->TryGetObject(Remap))
				{
					Error = Name + TEXT(": replace-node needs an object mapping old pin names to new names");
					return false;
				}
				for (const auto& Entry : (*Remap)->Values)
				{
					FString Source(Entry.Key.Len(), *Entry.Key);
					FString Destination;
					if (!NameFits(Source) || !Entry.Value->TryGetString(Destination) || !NameFits(Destination))
					{
						Error = Name + TEXT(": replace-node expects non-empty pin names");
						return false;
					}
					Operation.PinRemap.Add(MoveTemp(Source), MoveTemp(Destination));
				}
			}
			if (bHasNeighbor)
			{
				if (!Operation.Tokens[1].StartsWith(TEXT("title:")))
				{
					Error = Name + TEXT(": a neighbor selector requires title:Display Title.PinName.");
					return false;
				}
				if (!ParseNeighbors(*Values->Last(), Operation.Neighbors, Error))
				{
					Error = Name + TEXT(": ") + Error;
					return false;
				}
			}
		}
	}
	return true;
}

UEdGraph* FindGraph(UBlueprint& Blueprint, const FString& Address, FString& Error)
{
	TArray<UEdGraph*> Graphs;
	Blueprint.GetAllGraphs(Graphs);
	UEdGraph* Found = nullptr;
	for (auto* Graph : Graphs)
	{
		if (Graph->GetFName() == FName(*Address) || Graph->GetPathName(Blueprint.GetOutermost()) == Address)
		{
			if (Found)
			{
				Error = TEXT("Graph address is ambiguous: ") + Address;
				return nullptr;
			}
			Found = Graph;
		}
	}
	return Found;
}

FGraphEditor::FGraphEditor(UEdGraph& InGraph) : Graph(InGraph), bFreshFunction(K2GraphPlacement::IsBareFunction(InGraph)) {}

void FGraphEditor::FinishPlacement()
{
	int32 Placed = 0;
	if (bFreshFunction && bAddedNodes)
	{
		Placed = K2GraphPlacement::ArrangeNewFunction(Graph);
	}
	else if (!AwaitingPlacement.IsEmpty())
	{
		Placed = K2GraphPlacement::PlaceRewired(Graph, RemovedWires, AwaitingPlacement);
		Placed += K2GraphPlacement::PlaceNearConnections(Graph, AwaitingPlacement);
	}
	if (Placed > 0)
	{
		Graph.NotifyGraphChanged();
	}
}

UEdGraphNode* FGraphEditor::Node(const FString& Address) const
{
	if (UEdGraphNode* Node = Aliases.FindRef(Address))
	{
		return Node;
	}
	return MCPNodeAddress::Resolve(Graph, Address, MCPNodeAddress::EAddressMode::Patch);
}

UEdGraphPin* FGraphEditor::PinByTitle(const FString& Selector, EEdGraphPinDirection Direction,
	const FString* Expected, FString& Error, TConstArrayView<FNeighborSelector> Neighbors) const
{
	FString Title, PinName;
	Selector.Split(TEXT("."), &Title, &PinName, ESearchCase::CaseSensitive, ESearchDir::FromEnd);
	Title.TrimStartAndEndInline();
	if (Title.IsEmpty() || !NameFits(PinName))
	{
		Error = TEXT("Use title:Display Title.PinName");
		return nullptr;
	}

	const FName TargetPin(*PinName);
	UEdGraphPin* Found = nullptr;
	int32 Matches = 0;
	TArray<FString> Choices;
	TArray<const UEdGraphNode*, TInlineAllocator<2>> NamedNeighbors;
	for (const auto& Neighbor : Neighbors)
	{
		NamedNeighbors.Add(Node(Neighbor.Node));
	}
	const auto MatchesNeighbors = [&](const UEdGraphNode& Candidate)
	{
		for (int32 Index = 0; Index < Neighbors.Num(); ++Index)
		{
			if (!HasNeighbor(Candidate, Neighbors[Index], NamedNeighbors[Index]))
			{
				return false;
			}
		}
		return true;
	};
	for (const UEdGraphNode* Candidate : Graph.Nodes)
	{
		if (!Candidate || !MatchesTitle(*Candidate, Title) || !MatchesNeighbors(*Candidate))
		{
			continue;
		}
		for (auto* Current : Candidate->Pins)
		{
			if (!Current || Current->PinName != TargetPin || (Direction != EGPD_MAX && Current->Direction != Direction)
				|| (Expected && !MatchesDefault(*Current, *Expected)))
			{
				continue;
			}
			Found = Current;
			++Matches;
			if (Choices.Num() < 5)
			{
				const FString Value = Current->LinkedTo.IsEmpty()
					? Current->GetDefaultAsString().Left(48)
					: TEXT("(linked)");
				Choices.Add(FString::Printf(TEXT("%s=\"%s\""), *Candidate->GetName(), *Value.ReplaceCharWithEscapedChar()));
			}
		}
	}
	if (Matches == 1)
	{
		return Found;
	}
	Error = Matches == 0
		? TEXT("No pin matches title:") + Selector
			+ (!Neighbors.IsEmpty() ? TEXT(" with the specified neighbor") : Expected ? TEXT(" with the expected current value") : TEXT(""))
		: FString::Printf(TEXT("Ambiguous title:%s (%d matches). Use a node name or pin ID. Candidates: %s"),
			*Selector, Matches, *FString::Join(Choices, TEXT(", ")));
	return nullptr;
}

UEdGraphPin* FGraphEditor::Pin(const FString& Address, EEdGraphPinDirection Direction, FString& Error,
	const FString* Expected) const
{
	if (Address.StartsWith(TEXT("title:")))
	{
		return PinByTitle(Address.RightChop(6), Direction, Expected, Error);
	}

	FString NodeName, PinName;
	FGuid PinId;
	const bool bName = Address.Split(TEXT("."), &NodeName, &PinName) && NameFits(PinName);
	if (Address.StartsWith(TEXT("@")))
	{
		if (!PinIds.IsSet())
		{
			auto& Index = PinIds.Emplace();
			for (const UEdGraphNode* Candidate : Graph.Nodes)
			{
				for (const auto* Pin : Candidate->Pins)
				{
					if (!Pin)
					{
						continue;
					}
					const FString Full = (Candidate->NodeGuid.IsValid() ? Candidate->NodeGuid.ToString() + TEXT(":") : FString())
						+ Pin->PinId.ToString();
					const FTCHARToUTF8 Utf8(*Full);
					const FString Short = TEXT("@") + LexToString(FBlake3::HashBuffer(Utf8.Get(), Utf8.Length())).Left(8).ToLower();
					if (auto* Existing = Index.Find(Short))
					{
						Existing->Reset();
					}
					else
					{
						Index.Add(Short, Full);
					}
				}
			}
		}
		FString Short = Address;
		FString Label;
		Address.Split(TEXT("."), &Short, &Label);
		const auto* Full = PinIds->Find(Short.ToLower());
		if (!Full || Full->IsEmpty())
		{
			Error = TEXT("Unknown or ambiguous pin ID: ") + Address;
			return nullptr;
		}
		auto* Resolved = Pin(*Full, Direction, Error, Expected);
		if (Resolved && !Label.IsEmpty() && Resolved->PinName != FName(*Label))
		{
			Error = TEXT("Pin label does not match the inspected ID: ") + Address;
			return nullptr;
		}
		return Resolved;
	}
	if (!bName)
	{
		if (!Address.Split(TEXT(":"), &NodeName, &PinName))
		{
			NodeName.Reset();
			PinName = Address;
		}
		if (!FGuid::ParseExact(PinName, EGuidFormats::Digits, PinId))
		{
			Error = TEXT("Invalid pin address: ") + Address;
			return nullptr;
		}
	}
	UEdGraphPin* Found = nullptr;
	const UEdGraphNode* Target = NodeName.IsEmpty() ? nullptr : Node(NodeName);
	if (!NodeName.IsEmpty() && !Target)
	{
		Error = TEXT("Node not found or ambiguous: ") + NodeName;
		return nullptr;
	}
	const auto FindInNode = [&](const UEdGraphNode& Candidate)
	{
		for (auto* Current : Candidate.Pins)
		{
			if (!Current || (Direction != EGPD_MAX && Current->Direction != Direction)
				|| !(bName ? Current->PinName == FName(*PinName) : Current->PinId == PinId))
			{
				continue;
			}
			if (Found)
			{
				Error = TEXT("Ambiguous pin: ") + Address + TEXT(". Use the pin ID from inspection.");
				return false;
			}
			Found = Current;
		}
		return true;
	};
	if (Target)
	{
		if (!FindInNode(*Target))
		{
			return nullptr;
		}
	}
	else
	{
		for (const UEdGraphNode* Candidate : Graph.Nodes)
		{
			if (Candidate && !FindInNode(*Candidate))
			{
				return nullptr;
			}
		}
	}
	if (!Found)
	{
		Error = TEXT("Pin not found: ") + Address;
		if (Target)
		{
			TArray<FString> Names;
			for (const auto* Current : Target->Pins)
			{
				if (Current && (Direction == EGPD_MAX || Current->Direction == Direction))
				{
					Names.AddUnique(Current->PinName.ToString());
				}
				if (Names.Num() == 24)
				{
					break;
				}
			}
			if (!Names.IsEmpty())
			{
				Error += TEXT(". Available pins: ") + FString::Join(Names, TEXT(", "));
			}
		}
	}
	else if (Expected && !MatchesDefault(*Found, *Expected))
	{
		Error = TEXT("Current pin value differs from the expected value: ") + Address;
		return nullptr;
	}
	return Found;
}

bool FGraphEditor::IsAliasAvailable(const FString& Alias) const
{
	return NameFits(Alias) && !Alias.Contains(TEXT(".")) && Alias != TEXT("entry") && Alias != TEXT("return")
		&& !Aliases.Contains(Alias) && !Graph.Nodes.ContainsByPredicate([&](const UEdGraphNode* Node)
		{
			return Node->GetName() == Alias;
		});
}

bool FGraphEditor::Paste(const FOperation& Operation, FString& Error)
{
	for (const auto& Entry : Operation.PasteAliases)
	{
		if (!IsAliasAvailable(Entry.Key))
		{
			Error = TEXT("Invalid or duplicate node alias: ") + Entry.Key;
			return false;
		}
	}
	const FString& Clipboard = Operation.Tokens[1];
	if (!FEdGraphUtilities::CanImportNodesFromText(&Graph, Clipboard))
	{
		Error = TEXT("Clipboard text cannot be imported into this graph");
		return false;
	}

	const auto DelegateNames = PastedDelegateNames(Clipboard);
	Graph.Modify();
	NextX.Reset();
	TSet<UEdGraphNode*> Imported;
	FEdGraphUtilities::ImportNodesFromText(&Graph, Clipboard, Imported);
	if (Imported.IsEmpty())
	{
		Error = TEXT("Clipboard text produced no nodes");
		return false;
	}

	if (!Operation.PasteAliases.IsEmpty())
	{
		TMap<FGuid, UEdGraphNode*> ByClipboardGuid;
		for (auto* Node : Imported)
		{
			if (auto** Match = ByClipboardGuid.Find(Node->NodeGuid))
			{
				*Match = nullptr;
			}
			else
			{
				ByClipboardGuid.Add(Node->NodeGuid, Node);
			}
		}
		for (const auto& Entry : Operation.PasteAliases)
		{
			if (!Entry.Value.IsValid())
			{
				if (Imported.Num() != 1)
				{
					Error = TEXT("A single paste alias requires exactly one imported node. Use an alias-to-NodeGuid object for a fragment.");
					return false;
				}
				Aliases.Add(Entry.Key, *Imported.CreateConstIterator());
				continue;
			}

			auto* const* Match = ByClipboardGuid.Find(Entry.Value);
			if (!Match)
			{
				Error = TEXT("No imported node has NodeGuid ") + Entry.Value.ToString() + TEXT(" for alias: ") + Entry.Key;
				return false;
			}
			if (!*Match)
			{
				Error = TEXT("Multiple imported nodes have NodeGuid ") + Entry.Value.ToString() + TEXT(" for alias: ") + Entry.Key;
				return false;
			}
			Aliases.Add(Entry.Key, *Match);
		}
	}

	// Bind against clipboard identities before assigning fresh editor identities.
	for (auto* Node : Imported)
	{
		if (auto* Delegate = Cast<UK2Node_CreateDelegate>(Node))
		{
			// Unreal reconstructs the pasted node before external wires are restored and can clear its name.
			const auto* Handler = DelegateNames.Find(Node->NodeGuid);
			PastedDelegates.Add(Delegate, Handler ? *Handler : Delegate->GetFunctionName());
		}
		Node->CreateNewGuid();
	}
	return true;
}

bool FGraphEditor::FinalizePastedDelegates(FString& Error)
{
	for (const auto& Binding : PastedDelegates)
	{
		auto* Delegate = Binding.Key;
		if (!Graph.Nodes.Contains(Delegate)) continue;
		const FName Handler = Binding.Value;
		if (Handler.IsNone())
		{
			Error = TEXT("Pasted Create Event has no function or event name in the clipboard");
			return false;
		}
		const auto* ObjectPin = Delegate->GetObjectInPin();
		const auto* Scope = ObjectPin && ObjectPin->LinkedTo.Num() <= 1 ? Delegate->GetScopeClass() : nullptr;
		const auto* Function = Scope ? Scope->FindFunctionByName(Handler) : nullptr;
		const auto* Signature = Delegate->GetDelegateOutPin() ? Delegate->GetDelegateSignature() : nullptr;
		if (!Function || !Signature || !Signature->IsSignatureCompatibleWith(Function)
			|| !UEdGraphSchema_K2::FunctionCanBeUsedInDelegate(Function))
		{
			Error = TEXT("Pasted Create Event cannot bind ") + Handler.ToString()
				+ TEXT(". Check the target object and connect the output to a compatible delegate.");
			return false;
		}
		Delegate->Modify(false);
		Delegate->SetFunction(Handler);
		Delegate->HandleAnyChangeWithoutNotifying();
	}
	return true;
}

bool FGraphEditor::AddNode(const FOperation& Operation, FString& Error)
{
	const auto& Args = Operation.Tokens;
	const auto& Verb = Args[0];
	const FString& Alias = Args[1];
	if (!IsAliasAvailable(Alias))
	{
		Error = TEXT("Invalid or duplicate node alias: ") + Alias;
		return false;
	}

	if (Verb == TEXT("node"))
	{
		const FString Selector = Args.Num() == 4 ? Args[3] : FString();
		const FString Key = Args[2] + TEXT("\n") + Selector;
		auto* Action = NodeActions.FindRef(Key);
		if (!Action)
		{
			Action = FindNodeAction(Graph, Args[2], Selector, Error);
		}
		if (!Action)
		{
			return false;
		}
		NodeActions.Add(Key, Action);
		const auto PreviousNodes = Graph.Nodes;
		Graph.Modify();
		if (!NextX.IsSet())
		{
			NextX = K2GraphPlacement::AppendX(Graph);
		}
		auto* Node = Action->Invoke(&Graph, {}, FVector2D(*NextX, 0.0));
		if (!Node || !Graph.Nodes.Contains(Node) || PreviousNodes.Contains(Node))
		{
			Error = TEXT("The selected action did not create a new node in the target graph: ") + Args[2];
			return false;
		}
		NextX = Node->NodePosX + K2GraphPlacement::Measure(*Node).X + AppendGap;
		bAddedNodes = true;
		AwaitingPlacement.Add(Node);
		Aliases.Add(Alias, Node);
		return true;
	}

	UFunction* Function = nullptr;
	if (Verb == TEXT("call"))
	{
		FString Owner, Name;
		if (Args[2].Split(TEXT(":"), &Owner, &Name, ESearchCase::CaseSensitive, ESearchDir::FromEnd)
			&& NameFits(Name))
		{
			UClass* Class = Owner == TEXT("self")
				? FBlueprintEditorUtils::FindBlueprintForGraph(&Graph)->SkeletonGeneratedClass.Get()
				: LoadObject<UClass>(nullptr, *Owner);
			Function = Class ? Class->FindFunctionByName(FName(*Name)) : nullptr;
		}
		if (!Function || !UEdGraphSchema_K2::CanUserKismetCallFunction(Function))
		{
			Error = TEXT("Blueprint-callable function not found: ") + Args[2];
			return false;
		}
	}

	if (!NextX.IsSet())
	{
		NextX = K2GraphPlacement::AppendX(Graph);
	}
	const int32 X = *NextX;
	Graph.Modify();
	UK2Node* Node;
	if (Verb == TEXT("get-local") || Verb == TEXT("set-local"))
	{
		Node = CreateLocalNode(Operation, X, Error);
		if (!Node) return false;
	}
	else
	{
		FGraphNodeCreator<UK2Node> Creator(Graph);
		Node = Creator.CreateNode(false, Function ? UK2Node_CallFunction::StaticClass() : UK2Node_IfThenElse::StaticClass());
		if (Function) CastChecked<UK2Node_CallFunction>(Node)->SetFromFunction(Function);
		Node->NodePosX = X;
		Creator.Finalize();
	}
	NextX = Node->NodePosX + K2GraphPlacement::Measure(*Node).X + AppendGap;
	bAddedNodes = true;
	AwaitingPlacement.Add(Node);
	Aliases.Add(Alias, Node);
	return true;
}

bool FGraphEditor::PrepareInsertion(TConstArrayView<FOperation> Operations, FString& Error)
{
	if (AwaitingPlacement.IsEmpty() || Operations.Num() < 2 || Operations[1].Tokens[0] != TEXT("+")) return true;

	const auto& First = Operations[0].Tokens;
	FString LookupError;
	const auto* Source = Pin(First[1], EGPD_Output, LookupError);
	const auto* Target = Pin(First[2], EGPD_Input, LookupError);
	if (!Source || !Target || Source->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec
		|| Target->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec) return true;

	const bool bFromNew = AwaitingPlacement.Contains(Source->GetOwningNode());
	const bool bToNew = AwaitingPlacement.Contains(Target->GetOwningNode());
	if (bFromNew == bToNew) return true;
	const auto* OriginalSource = bFromNew ? (Target->LinkedTo.Num() == 1 ? Target->LinkedTo[0] : nullptr) : Source;
	const auto* OriginalTarget = bToNew ? (Source->LinkedTo.Num() == 1 ? Source->LinkedTo[0] : nullptr) : Target;
	if (!OriginalSource || !OriginalTarget || OriginalSource->LinkedTo.Num() != 1
		|| OriginalSource->LinkedTo[0] != OriginalTarget || OriginalTarget->LinkedTo.Num() != 1) return true;

	TMap<const UEdGraphNode*, const UEdGraphPin*> NextInputs;
	auto RecordLink = [&](const UEdGraphPin* From, const UEdGraphPin* To)
	{
		const auto* Owner = From->GetOwningNode();
		if (From != OriginalSource && !AwaitingPlacement.Contains(Owner)) return;
		auto& Next = NextInputs.FindOrAdd(Owner, To);
		if (Next != To) Next = nullptr;
	};
	for (const UEdGraphNode* Node : AwaitingPlacement)
	{
		for (const UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin || Pin->Direction != EGPD_Output || Pin->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec) continue;
			for (const UEdGraphPin* Linked : Pin->LinkedTo)
			{
				if (Linked) RecordLink(Pin, Linked);
			}
		}
	}
	const FString* SourceAddress = nullptr;
	const FString* TargetAddress = nullptr;
	for (const FOperation& Operation : Operations)
	{
		const auto& Args = Operation.Tokens;
		if (Args[0] != TEXT("+")) break;
		const auto* From = Pin(Args[1], EGPD_Output, LookupError);
		const auto* To = Pin(Args[2], EGPD_Input, LookupError);
		if (!From || !To || From->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec
			|| To->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec) continue;
		RecordLink(From, To);
		if (From == OriginalSource) SourceAddress = &Args[1];
		if (To == OriginalTarget) TargetAddress = &Args[2];
	}
	if (!SourceAddress || !TargetAddress) return true;

	const auto* Input = NextInputs.FindRef(OriginalSource->GetOwningNode());
	TSet<const UEdGraphNode*> Visited;
	while (Input && AwaitingPlacement.Contains(Input->GetOwningNode()) && !Visited.Contains(Input->GetOwningNode()))
	{
		const auto* Node = Input->GetOwningNode();
		Visited.Add(Node);
		Input = NextInputs.FindRef(Node);
	}
	if (!Visited.IsEmpty() && Input == OriginalTarget)
	{
		// Prove the full path through new nodes before removing the old edge.
		return Apply({{TEXT("-"), *SourceAddress, *TargetAddress}}, Error);
	}
	return true;
}

bool FGraphEditor::ReplaceNode(const FOperation& Operation, FString& Error)
{
	const auto& Args = Operation.Tokens;
	auto* Old = Node(Args[1]);
	auto* Replacement = Node(Args[2]);
	if (!Old || !Replacement || Old == Replacement || !Old->CanUserDeleteNode())
	{
		Error = TEXT("replace-node requires a deletable source and a different replacement in the same graph");
		return false;
	}
	const auto HasLinks = [](const UEdGraphPin* Pin) { return Pin && !Pin->LinkedTo.IsEmpty(); };
	if (Replacement->Pins.ContainsByPredicate(HasLinks))
	{
		Error = TEXT("replace-node requires an unconnected replacement");
		return false;
	}

	struct FTransfer
	{
		FEdGraphPinReference OldPin;
		FEdGraphPinReference NewPin;
		FEdGraphPinReference Peer;
		bool bOutput;
	};
	TArray<FTransfer> Transfers;
	TSet<UEdGraphPin*> Destinations;
	TSet<FString> UsedMappings;
	for (auto* Pin : Old->Pins)
	{
		if (!HasLinks(Pin))
		{
			continue;
		}
		const FString OldName = Pin->PinName.ToString();
		const FString* Remapped = Operation.PinRemap.Find(OldName);
		const FName NewName = Remapped ? FName(**Remapped) : Pin->PinName;
		if (Remapped)
		{
			UsedMappings.Add(OldName);
		}
		UEdGraphPin* Destination = nullptr;
		for (auto* Candidate : Replacement->Pins)
		{
			if (Candidate && Candidate->PinName == NewName && Candidate->Direction == Pin->Direction && !Candidate->bOrphanedPin)
			{
				if (Destination)
				{
					Error = TEXT("replace-node found an ambiguous replacement pin for ") + OldName;
					return false;
				}
				Destination = Candidate;
			}
		}
		if (!Destination || Destinations.Contains(Destination) || !(Destination->PinType == Pin->PinType))
		{
			Error = TEXT("replace-node has no unique replacement pin of the same type for ") + OldName;
			return false;
		}
		Destinations.Add(Destination);
		for (auto* Peer : Pin->LinkedTo)
		{
			if (!Peer || Peer->GetOwningNode() == Old || !Peer->LinkedTo.Contains(Pin))
			{
				Error = TEXT("replace-node cannot transfer a self-link or invalid link on ") + OldName;
				return false;
			}
			Transfers.Add({Pin, Destination, Peer, Pin->Direction == EGPD_Output});
		}
	}
	if (UsedMappings.Num() != Operation.PinRemap.Num())
	{
		Error = TEXT("replace-node pin mapping must name connected source pins");
		return false;
	}

	auto* Schema = CastChecked<UEdGraphSchema_K2>(Graph.GetSchema());
	// The patch runner reloads unsaved packages on failure, including changes made during schema callbacks.
	for (const auto& Transfer : Transfers)
	{
		auto* OldPin = Transfer.OldPin.Get();
		auto* Peer = Transfer.Peer.Get();
		if (!OldPin || !Peer || !OldPin->LinkedTo.Contains(Peer))
		{
			Error = TEXT("replace-node lost an original connection during transfer");
			return false;
		}
		Schema->BreakSinglePinLink(OldPin, Peer);
	}
	for (const auto& Transfer : Transfers)
	{
		auto* NewPin = Transfer.NewPin.Get();
		auto* Peer = Transfer.Peer.Get();
		auto* From = Transfer.bOutput ? NewPin : Peer;
		auto* To = Transfer.bOutput ? Peer : NewPin;
		if (!From || !To || Schema->CanCreateConnection(From, To).Response != CONNECT_RESPONSE_MAKE
			|| !Schema->TryCreateConnection(From, To))
		{
			Error = TEXT("replace-node could not preserve every connection without conversion or displacement");
			return false;
		}
	}
	for (const auto& Transfer : Transfers)
	{
		auto* NewPin = Transfer.NewPin.Get();
		auto* Peer = Transfer.Peer.Get();
		if (!NewPin || !Peer || !NewPin->LinkedTo.Contains(Peer) || !Peer->LinkedTo.Contains(NewPin))
		{
			Error = TEXT("replace-node could not verify the transferred connections");
			return false;
		}
	}
	if (Old->Pins.ContainsByPredicate(HasLinks))
	{
		Error = TEXT("replace-node left connections on the original node");
		return false;
	}

	Graph.Modify();
	Replacement->Modify();
	Replacement->NodePosX = Old->NodePosX;
	Replacement->NodePosY = Old->NodePosY;
	Old->Modify();
	for (auto& Entry : Aliases)
	{
		if (Entry.Value == Old)
		{
			Entry.Value = Replacement;
		}
	}
	AwaitingPlacement.Remove(Old);
	AwaitingPlacement.Remove(Replacement);
	Old->DestroyNode();
	if (Graph.Nodes.Contains(Old))
	{
		Error = TEXT("replace-node could not remove the original node");
		return false;
	}
	PinIds.Reset();
	return true;
}

bool FGraphEditor::Apply(const FOperation& Operation, FString& Error, FEditedPins* EditedPins, bool* Changed, bool bTrackRemovedWire)
{
	const auto& Args = Operation.Tokens;
	const auto& Verb = Args[0];
	if (Verb == TEXT("paste"))
	{
		return Paste(Operation, Error);
	}
	if (Verb == TEXT("call") || Verb == TEXT("branch") || Verb == TEXT("node")
		|| Verb == TEXT("get-local") || Verb == TEXT("set-local"))
	{
		return AddNode(Operation, Error);
	}
	if (IsLocalDeclarationOperation(Verb))
	{
		return EditLocal(Operation, Error);
	}
	if (Verb == TEXT("replace-node"))
	{
		return ReplaceNode(Operation, Error);
	}

	auto* Schema = CastChecked<UEdGraphSchema_K2>(Graph.GetSchema());
	if (Verb == TEXT("delete"))
	{
		auto* Target = Node(Args[1]);
		if (!Target || !Target->CanUserDeleteNode())
		{
			Error = TEXT("Node is missing or cannot be deleted: ") + Args[1];
			return false;
		}
		const bool bReconnect = Args.Num() == 3 && Args[2] == TEXT("reconnect");
		if ((Args.Num() == 3 && !bReconnect && Args[2] != TEXT("disconnect"))
			|| (Args.Num() == 2 && Target->Pins.ContainsByPredicate([](const UEdGraphPin* Pin)
			{
				return Pin && !Pin->LinkedTo.IsEmpty();
			})))
		{
			Error = TEXT("Deleting a connected node requires disconnect or reconnect");
			return false;
		}
		const auto Removal = K2GraphPlacement::CaptureRemoval(*Target);
		if (bReconnect && (!Removal || Removal->Destinations.Num() != 1))
		{
			Error = TEXT("Reconnecting requires one linked predecessor and one linked successor");
			return false;
		}
		for (auto It = Aliases.CreateIterator(); It; ++It)
		{
			if (It.Value() == Target)
			{
				It.RemoveCurrent();
			}
		}
		Graph.Modify();
		Target->Modify();
		AwaitingPlacement.Remove(Target);
		Target->DestroyNode();
		if (Graph.Nodes.Contains(Target))
		{
			Error = TEXT("Unreal could not remove the node: ") + Args[1];
			return false;
		}
		if (bReconnect)
		{
			auto* From = Removal->Source.Get();
			auto* To = Removal->Destinations[0].Get();
			if (!From || !To || (!From->LinkedTo.Contains(To) && (Schema->CanCreateConnection(From, To).Response != CONNECT_RESPONSE_MAKE
				|| !Schema->TryCreateConnection(From, To))))
			{
				Error = TEXT("Cannot reconnect the predecessor and successor without changing other links");
				return false;
			}
		}
		if (Removal) K2GraphPlacement::CompactRemoval(Graph, *Removal);
		return true;
	}
	if (Verb == TEXT("replace"))
	{
		const FOperation Disconnect{{TEXT("-"), Args[1], Args[2]}, {}};
		const FOperation Link{{TEXT("+"), Args[3], Args[4]}, {}};
		return Apply(Disconnect, Error) && Apply(Link, Error);
	}
	if (Verb == TEXT("insert"))
	{
		const FOperation Disconnect{{TEXT("-"), Args[1], Args[2]}, {}};
		const FOperation FirstLink{{TEXT("+"), Args[1], Args[3]}, {}};
		const FOperation SecondLink{{TEXT("+"), Args[4], Args[2]}, {}};
		if (!Apply(Disconnect, Error, nullptr, nullptr, false) || !Apply(FirstLink, Error)
			|| !Apply(SecondLink, Error)) return false;
		FString LayoutError;
		auto* From = Pin(Args[1], EGPD_Output, LayoutError);
		auto* To = Pin(Args[2], EGPD_Input, LayoutError);
		auto* InsertIn = Pin(Args[3], EGPD_Input, LayoutError);
		auto* InsertOut = Pin(Args[4], EGPD_Output, LayoutError);
		if (From && To && InsertIn && InsertOut && From->LinkedTo.Contains(InsertIn) && InsertOut->LinkedTo.Contains(To))
		{
			for (auto* Node : K2GraphPlacement::PlaceInserted(Graph, *From, *To, *InsertIn, *InsertOut)) AwaitingPlacement.Remove(Node);
			NextX.Reset();
		}
		return true;
	}

	const bool bDefault = Verb == TEXT("=") || Verb == TEXT("reset");
	const FString* Expected = Verb == TEXT("=") && Args.Num() == 4 ? &Args[3] : nullptr;
	auto* First = !Operation.Neighbors.IsEmpty()
		? PinByTitle(Args[1].RightChop(6), EGPD_Input, nullptr, Error, Operation.Neighbors)
		: Pin(Args[1], bDefault ? EGPD_Input : EGPD_Output, Error, Expected);
	FString OldValueError;
	if (!First && Expected && Changed)
	{
		FString LookupError;
		First = Pin(Args[1], EGPD_Input, LookupError);
		if (First)
		{
			OldValueError = MoveTemp(Error);
			Error.Reset();
		}
	}
	if (!First)
	{
		return false;
	}
	if (bDefault)
	{
		if (First->Direction != EGPD_Input || First->bDefaultValueIsReadOnly || First->bDefaultValueIsIgnored
			|| !First->LinkedTo.IsEmpty())
		{
			Error = TEXT("Pin does not accept a default: ") + Args[1];
			return false;
		}
		const bool bScalar = IsScalarCallDefault(*First);
		const FEdGraphPinReference Address(First);
		if (EditedPins && EditedPins->bComplete)
		{
			EditedPins->bComplete = bScalar;
			if (EditedPins->bComplete)
			{
				EditedPins->ByNode.FindOrAdd(First->GetOwningNode()->GetFName()).Add(First->PinId);
			}
		}
		if (Verb == TEXT("reset"))
		{
			First->GetOwningNode()->Modify(false);
			Schema->ResetPinToAutogeneratedDefaultValue(First);
			const auto* Actual = Address.Get();
			if (bScalar && (!Actual || !Actual->DoesDefaultValueMatchAutogenerated()))
			{
				Error = TEXT("Unreal could not reset the pin: ") + Args[1];
				return false;
			}
			return true;
		}
		FString Value;
		TObjectPtr<UObject> Object;
		FText Text;
		Schema->GetPinDefaultValuesFromString(First->PinType, First->GetOwningNode(), Args[2], Value, Object, Text, false);
		Error = Schema->IsPinDefaultValid(First, Value, Object, Text);
		if (Changed && Error.IsEmpty() && bScalar && !Object && !First->DefaultObject
			&& Text.IsEmpty() && First->DefaultTextValue.IsEmpty()
			&& First->DefaultValue.Equals(Value, ESearchCase::CaseSensitive))
		{
			*Changed = false;
			return true;
		}
		if (!OldValueError.IsEmpty())
		{
			Error = MoveTemp(OldValueError);
		}
		if (!Error.IsEmpty())
		{
			return false;
		}
		First->GetOwningNode()->Modify(false);
		Schema->TrySetDefaultValue(*First, Args[2]);
		const auto* Actual = Address.Get();
		if (bScalar && (!Actual || !Actual->DefaultValue.Equals(Value, ESearchCase::CaseSensitive) || Actual->DefaultObject != Object))
		{
			Error = TEXT("Unreal did not retain the requested pin value: ") + Args[1];
			return false;
		}
		return true;
	}

	auto* Second = Pin(Args[2], EGPD_Input, Error);
	if (!Second)
	{
		return false;
	}
	if (Verb == TEXT("-"))
	{
		if (!First->LinkedTo.Contains(Second))
		{
			Error = TEXT("Pins are not connected");
			return false;
		}
		const FEdGraphPinReference From(First);
		const FEdGraphPinReference To(Second);
		First->GetOwningNode()->Modify(false);
		Second->GetOwningNode()->Modify(false);
		Schema->BreakSinglePinLink(First, Second);
		const auto* ActualFrom = From.Get();
		const auto* ActualTo = To.Get();
		if (ActualFrom && ActualTo && (ActualFrom->LinkedTo.Contains(ActualTo) || ActualTo->LinkedTo.Contains(ActualFrom)))
		{
			Error = TEXT("Unreal did not disconnect the requested pins");
			return false;
		}
		if (bTrackRemovedWire && ActualFrom && ActualTo && ActualFrom->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec
			&& !AwaitingPlacement.Contains(ActualFrom->GetOwningNode()) && !AwaitingPlacement.Contains(ActualTo->GetOwningNode()))
		{
			RemovedWires.Add({From, To});
		}
		return true;
	}
	if (First->LinkedTo.Contains(Second))
	{
		return true;
	}
	const auto Response = Schema->CanCreateConnection(First, Second);
	if (Response.Response != CONNECT_RESPONSE_MAKE
		&& Response.Response != CONNECT_RESPONSE_MAKE_WITH_CONVERSION_NODE
		&& Response.Response != CONNECT_RESPONSE_MAKE_WITH_PROMOTION)
	{
		Error = TEXT("Cannot connect ") + Args[1] + TEXT(" to ") + Args[2] + TEXT(": ") + Response.Message.ToString();
		return false;
	}
	First->GetOwningNode()->Modify(false);
	Second->GetOwningNode()->Modify(false);
	if (!Schema->TryCreateConnection(First, Second))
	{
		Error = TEXT("Cannot connect ") + Args[1] + TEXT(" to ") + Args[2] + TEXT(": ") + Response.Message.ToString();
		return false;
	}
	return true;
}
}

FString UK2WorkbenchAssetLibrary::DescribeNodeActions(UBlueprint* Blueprint, const FString& GraphAddress,
	const FString& Query, const FString& PinAddress, int32 Limit)
{
	using namespace RustUAsset;
	const auto Result = MakeShared<FJsonObject>();
	FString Error;
	auto* Graph = Blueprint ? FindGraph(*Blueprint, GraphAddress, Error) : nullptr;
	if (!Graph || !Graph->GetSchema()->IsA<UEdGraphSchema_K2>())
	{
		Error = Error.IsEmpty() ? TEXT("K2 graph not found: ") + GraphAddress : Error;
	}
	FBlueprintActionFilter Filter;
	if (Error.IsEmpty())
	{
		Filter.Context.Graphs.Add(Graph);
		Filter.Context.Blueprints.Add(Blueprint);
		if (!PinAddress.IsEmpty())
		{
			if (auto* Pin = FGraphEditor(*Graph).Pin(PinAddress, EGPD_MAX, Error))
			{
				Filter.Context.Pins.Add(Pin);
			}
		}
	}
	TArray<TSharedPtr<FJsonValue>> Rows;
	if (Error.IsEmpty())
	{
		const bool bClassPath = Query.StartsWith(TEXT("/"));
		TMap<FString, const UBlueprintNodeSpawner*> Candidates;
		for (const auto& Entry : FBlueprintActionDatabase::Get().GetAllActions())
		{
			const auto* Owner = Entry.Key.ResolveObjectPtr();
			if (!Owner)
			{
				continue;
			}
			for (const UBlueprintNodeSpawner* Spawner : Entry.Value)
			{
				const auto* Class = Spawner->NodeClass.Get();
				if (!Class || !Class->IsChildOf(UK2Node::StaticClass()) || (bClassPath && Class->GetPathName() != Query))
				{
					continue;
				}
				const FString Title = Spawner->GetUiSpec(Filter.Context, {}).MenuName.ToString();
				FBlueprintActionInfo Action(Owner, Spawner);
				if ((!bClassPath && !Title.Contains(Query) && !Class->GetName().Contains(Query))
					|| Filter.IsFiltered(Action))
				{
					continue;
				}
				const FString Key = Title + TEXT("\n") + Class->GetPathName() + TEXT("\n") + Spawner->GetSpawnerSignature().ToString();
				Candidates.FindOrAdd(Key, Spawner);
			}
		}
		Candidates.KeySort(TLess<FString>());
		for (const auto& Entry : Candidates)
		{
			if (Rows.Num() >= FMath::Clamp(Limit, 1, 25))
			{
				break;
			}
			const auto* Spawner = Entry.Value;
			const auto Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("class"), Spawner->NodeClass->GetPathName());
			const FString Title = Spawner->GetUiSpec(Filter.Context, {}).MenuName.ToString();
			const FString Signature = Spawner->GetSpawnerSignature().ToString();
			Row->SetStringField(TEXT("title"), Title);
			Row->SetStringField(TEXT("action"), Signature.IsEmpty() ? Title : Signature);
			if (auto* Template = Spawner->GetTemplateNode(Graph))
			{
				// Commandlets can reach Python before the action database primes cached templates.
				if (Template->Pins.IsEmpty())
				{
					Template->AllocateDefaultPins();
				}
				TArray<TSharedPtr<FJsonValue>> Pins;
				for (const auto* Pin : Template->Pins)
				{
					if (Pin && !Pin->bHidden && !Pin->bNotConnectable)
					{
						TArray<TSharedPtr<FJsonValue>> Description;
						Description.Add(MakeShared<FJsonValueString>(Pin->PinName.ToString()));
						Description.Add(MakeShared<FJsonValueString>(Pin->Direction == EGPD_Input ? TEXT("in") : TEXT("out")));
						Description.Add(MakeShared<FJsonValueString>(Pin->PinType.PinCategory.ToString()));
						Pins.Add(MakeShared<FJsonValueArray>(MoveTemp(Description)));
					}
				}
				if (Pins.IsEmpty())
				{
					Row->SetStringField(TEXT("template"), TEXT("no visible pins in this placement context"));
				}
				Row->SetArrayField(TEXT("pins"), MoveTemp(Pins));
			}
			else
			{
				Row->SetStringField(TEXT("template"), TEXT("unavailable without placement context"));
			}
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
		Result->SetBoolField(TEXT("more"), Candidates.Num() > Rows.Num());
		Result->SetArrayField(TEXT("actions"), MoveTemp(Rows));
	}
	Result->SetBoolField(TEXT("success"), Error.IsEmpty());
	if (!Error.IsEmpty())
	{
		Result->SetStringField(TEXT("error"), Error);
	}
	FString Json;
	FJsonSerializer::Serialize(Result, TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Json));
	return Json;
}
