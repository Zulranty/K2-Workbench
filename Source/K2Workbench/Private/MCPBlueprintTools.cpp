#include "MCPCommandHandler.h"
#include "MCPGraphPlacement.h"
#include "MCPBlueprintEdit.h"
#include "MCPResponse.h"

#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraphNode_Comment.h"
#include "EdGraphSchema_K2.h"
#include "EdGraphUtilities.h"
#include "HAL/FileManager.h"
#include "K2Node_Event.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_Knot.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "ScopedTransaction.h"

namespace
{
FString NodeId(const UEdGraphNode& Node)
{
	return Node.NodeGuid.ToString(EGuidFormats::Digits);
}

bool ParseNodeIds(const FJsonObject& Params, TSet<FGuid>& Ids)
{
	TArray<FString> Raw;
	if (!Params.HasField(TEXT("nodes"))) return true;
	if (!Params.TryGetStringArrayField(TEXT("nodes"), Raw) || Raw.IsEmpty()) return false;
	for (const FString& Text : Raw)
	{
		FGuid Id;
		if (!FGuid::Parse(Text, Id) || !Id.IsValid() || Ids.Contains(Id)) return false;
		Ids.Add(Id);
	}
	return true;
}

TSharedRef<FJsonObject> BlueprintToolError(const TCHAR* Code, const FString& Error)
{
	return MCPResponse::Fail(MakeShared<FJsonObject>(), Code, Error);
}

TSharedRef<FJsonObject> PinRef(const UEdGraphPin& Pin)
{
	const auto Ref = MakeShared<FJsonObject>();
	Ref->SetStringField(TEXT("node"), NodeId(*Pin.GetOwningNode()));
	Ref->SetStringField(TEXT("pin"), Pin.PinName.ToString());
	Ref->SetStringField(TEXT("id"), Pin.PinId.ToString(EGuidFormats::Digits));
	Ref->SetStringField(TEXT("dir"), Pin.Direction == EGPD_Input ? TEXT("in") : TEXT("out"));
	return Ref;
}

FString LayoutRevision(const UEdGraph& Graph)
{
	FString State;
	for (const UEdGraphNode* Node : Graph.Nodes)
	{
		if (!Node) continue;
		State.Appendf(TEXT("%s:%d,%d,%d,%d;"), *NodeId(*Node), Node->NodePosX, Node->NodePosY, Node->NodeWidth, Node->NodeHeight);
		const FString Title = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		State.Appendf(TEXT("%d:%s;%d:%s;"), Title.Len(), *Title, Node->NodeComment.Len(), *Node->NodeComment);
		for (const UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin) continue;
			State.Appendf(TEXT("%s:%d:%s:%d;"), *Pin->PinId.ToString(EGuidFormats::Digits),
				static_cast<int32>(Pin->Direction), *Pin->PinType.PinCategory.ToString(), Pin->bHidden ? 1 : 0);
			const FString PinName = Pin->PinName.ToString();
			const FString Default = Pin->GetDefaultAsString();
			State.Appendf(TEXT("%d:%s;%d:%s;"), PinName.Len(), *PinName, Default.Len(), *Default);
			for (const UEdGraphPin* Linked : Pin->LinkedTo)
			{
				if (Linked && Linked->GetOwningNode())
				{
					State.Appendf(TEXT("%s.%s;"), *NodeId(*Linked->GetOwningNode()), *Linked->PinId.ToString(EGuidFormats::Digits));
				}
			}
		}
	}
	uint8 Hash[FSHA1::DigestSize];
	FSHA1::HashBuffer(*State, State.Len() * sizeof(TCHAR), Hash);
	return BytesToHex(Hash, UE_ARRAY_COUNT(Hash)).ToLower();
}

TSharedPtr<FJsonObject> ReadLayoutGeometry(UEdGraph& Graph, const TSet<FGuid>& Selection)
{
	TSet<FGuid> Visible = Selection;
	int32 Selected = 0;
	for (const UEdGraphNode* Node : Graph.Nodes)
	{
		if (!Node || !Selection.Contains(Node->NodeGuid)) continue;
		++Selected;
		for (const UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin) continue;
			for (const UEdGraphPin* Linked : Pin->LinkedTo)
			{
				const auto* Other = Linked ? Linked->GetOwningNode() : nullptr;
				if (Other && Other->GetGraph() == &Graph) Visible.Add(Other->NodeGuid);
			}
		}
	}
	if (Selected != Selection.Num()) return nullptr;

	TArray<TSharedPtr<FJsonValue>> Nodes, Edges;
	for (UEdGraphNode* Node : Graph.Nodes)
	{
		if (!Node || (!Selection.IsEmpty() && !Visible.Contains(Node->NodeGuid))) continue;
		const bool bComment = Node->IsA<UEdGraphNode_Comment>();
		TMap<const UEdGraphPin*, FIntPoint> Offsets;
		const FIntPoint Size = bComment ? FIntPoint(FMath::Max(1, Node->NodeWidth), FMath::Max(1, Node->NodeHeight))
			: K2GraphPlacement::Measure(*Node, &Offsets);
		const auto Row = MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("id"), NodeId(*Node));
		Row->SetStringField(TEXT("title"), Node->GetNodeTitle(ENodeTitleType::ListView).ToString());
		Row->SetStringField(TEXT("type"), Node->GetClass()->GetName());
		Row->SetNumberField(TEXT("x"), Node->NodePosX);
		Row->SetNumberField(TEXT("y"), Node->NodePosY);
		Row->SetNumberField(TEXT("width"), Size.X);
		Row->SetNumberField(TEXT("height"), Size.Y);
		if (bComment) Row->SetBoolField(TEXT("comment"), true);
		if (!Selection.IsEmpty() && !Selection.Contains(Node->NodeGuid)) Row->SetBoolField(TEXT("boundary"), true);

		TArray<TSharedPtr<FJsonValue>> Pins;
		int32 InputIndex = 0, OutputIndex = 0;
		for (const UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin || (Pin->bHidden && Pin->LinkedTo.IsEmpty())) continue;
			const bool bInput = Pin->Direction == EGPD_Input;
			const int32 Index = bInput ? InputIndex++ : OutputIndex++;
			const auto* Offset = Offsets.Find(Pin);
			const FString PinId = Pin->PinId.ToString(EGuidFormats::Digits);
			TArray<TSharedPtr<FJsonValue>> Tuple{
				MakeShared<FJsonValueString>(PinId), MakeShared<FJsonValueString>(Pin->PinName.ToString()),
				MakeShared<FJsonValueString>(bInput ? TEXT("in") : TEXT("out")),
				MakeShared<FJsonValueString>(Pin->PinType.PinCategory.ToString()),
				MakeShared<FJsonValueNumber>(Offset ? Offset->X : (bInput ? 0 : Size.X)),
				MakeShared<FJsonValueNumber>(Offset ? Offset->Y : FMath::Min(Size.Y, 40 + Index * 24))};
			Pins.Add(MakeShared<FJsonValueArray>(MoveTemp(Tuple)));
			if (bInput) continue;
			for (const UEdGraphPin* Linked : Pin->LinkedTo)
			{
				const auto* Other = Linked ? Linked->GetOwningNode() : nullptr;
				if (!Other || Other->GetGraph() != &Graph
					|| (!Selection.IsEmpty() && !Visible.Contains(Other->NodeGuid))) continue;
				TArray<TSharedPtr<FJsonValue>> Edge{
					MakeShared<FJsonValueString>(NodeId(*Node)), MakeShared<FJsonValueString>(PinId),
					MakeShared<FJsonValueString>(NodeId(*Other)), MakeShared<FJsonValueString>(Linked->PinId.ToString(EGuidFormats::Digits))};
				Edges.Add(MakeShared<FJsonValueArray>(MoveTemp(Edge)));
			}
		}
		Row->SetArrayField(TEXT("pins"), MoveTemp(Pins));
		Nodes.Add(MakeShared<FJsonValueObject>(Row));
	}
	const auto Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("graph"), Graph.GetName());
	Result->SetStringField(TEXT("revision"), LayoutRevision(Graph));
	Result->SetArrayField(TEXT("positions"), MoveTemp(Nodes));
	Result->SetArrayField(TEXT("edges"), MoveTemp(Edges));
	return Result;
}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleBlueprintSnapshot(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Mode, Error;
	if (!Params || !Params->TryGetStringField(TEXT("asset"), Path))
		return BlueprintToolError(TEXT("missing_asset"), TEXT("Provide asset."));
	Params->TryGetStringField(TEXT("mode"), Mode);
	if (Mode.IsEmpty()) Mode = TEXT("inventory");
	if (Mode != TEXT("inventory") && Mode != TEXT("links") && Mode != TEXT("export") && Mode != TEXT("transfer")
		&& Mode != TEXT("layout") && Mode != TEXT("geometry"))
		return BlueprintToolError(TEXT("invalid_mode"), Mode);
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, Error);
	if (!Blueprint) return BlueprintToolError(TEXT("blueprint_not_found"), Error);

	TArray<UEdGraph*> Graphs;
	TArray<FString> Names;
	TSet<FGuid> Ids;
	if (!ParseNodeIds(*Params, Ids) || (Params->HasField(TEXT("graphs"))
		&& !Params->TryGetStringArrayField(TEXT("graphs"), Names)))
		return BlueprintToolError(TEXT("invalid_selection"), TEXT("Use graph names and unique full node GUIDs."));
	if ((!Ids.IsEmpty() || Mode == TEXT("transfer") || Mode == TEXT("layout") || Mode == TEXT("geometry")) && Names.Num() != 1)
		return BlueprintToolError(TEXT("graph_required"), TEXT("Select exactly one graph."));
	if (Mode == TEXT("transfer") && Ids.IsEmpty())
		return BlueprintToolError(TEXT("nodes_required"), TEXT("Select nodes to transfer."));

	if (Names.IsEmpty())
	{
		Blueprint->GetAllGraphs(Graphs);
	}
	else
	{
		for (const FString& Name : Names)
		{
			UEdGraph* Graph = FindGraphByName(Blueprint, Name, Error);
			if (!Graph) return BlueprintToolError(TEXT("graph_not_found"), Error);
			Graphs.AddUnique(Graph);
		}
	}
	const auto Result = MakeShared<FJsonObject>();
	UEdGraph* Target = nullptr;
	if (Mode == TEXT("transfer"))
	{
		FString TargetName, TargetAsset;
		if (!Params->TryGetStringField(TEXT("target"), TargetName))
			return BlueprintToolError(TEXT("target_required"), TEXT("Provide the destination graph."));
		Params->TryGetStringField(TEXT("targetAsset"), TargetAsset);
		UBlueprint* Destination = TargetAsset.IsEmpty() ? Blueprint : LoadBlueprintByPath(TargetAsset, Error);
		if (!Destination) return BlueprintToolError(TEXT("target_not_found"), Error);
		Target = FindGraphByName(Destination, TargetName, Error);
		if (!Target) return BlueprintToolError(TEXT("target_not_found"), Error);
		Result->SetStringField(TEXT("target"), Target->GetName());
		Result->SetStringField(TEXT("targetAsset"), Destination->GetPathName());
	}

	TArray<TSharedPtr<FJsonValue>> Rows;
	TArray<FString> WrittenFiles;
	const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("K2Workbench/Clipboard"));
	for (UEdGraph* Graph : Graphs)
	{
		if (!Graph) continue;
		if (Mode == TEXT("geometry"))
		{
			const auto Geometry = ReadLayoutGeometry(*Graph, Ids);
			if (!Geometry) return BlueprintToolError(TEXT("node_not_found"), TEXT("At least one GUID is absent from the source graph."));
			Rows.Add(MakeShared<FJsonValueObject>(Geometry));
			continue;
		}
		const auto Row = MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("graph"), Graph->GetName());
		TArray<TSharedPtr<FJsonValue>> Issues, Boundary, Positions, Selected;
		TSet<UObject*> ToExport;
		TSet<const UEdGraphNode*> InGraph;
		const bool bInspectPins = Mode == TEXT("links") || Mode == TEXT("transfer") || Mode == TEXT("layout");
		if (bInspectPins)
		{
			for (const UEdGraphNode* Node : Graph->Nodes)
				if (Node) InGraph.Add(Node);
		}
		int32 Count = 0;
		for (UEdGraphNode* Node : Graph->Nodes)
		{
			if (!Node || (!Ids.IsEmpty() && !Ids.Contains(Node->NodeGuid) && Mode != TEXT("layout"))) continue;
			++Count;
			if (Mode == TEXT("export") || Mode == TEXT("transfer")) ToExport.Add(Node);
			if (Mode == TEXT("transfer"))
			{
				if (Node->IsA<UK2Node_FunctionEntry>() || Node->IsA<UK2Node_FunctionResult>()
					|| Node->IsA<UK2Node_Event>() || !Node->CanDuplicateNode() || !Node->CanPasteHere(Target))
					return BlueprintToolError(TEXT("node_not_transferable"), NodeId(*Node));
				Selected.Add(MakeShared<FJsonValueString>(NodeId(*Node)));
			}
			TSharedPtr<FJsonObject> Position;
			TArray<TSharedPtr<FJsonValue>> Neighbors;
			if (Mode == TEXT("layout"))
			{
				Position = MakeShared<FJsonObject>();
				Position->SetStringField(TEXT("id"), NodeId(*Node));
				Position->SetStringField(TEXT("type"), Node->GetClass()->GetName());
				Position->SetNumberField(TEXT("x"), Node->NodePosX);
				Position->SetNumberField(TEXT("y"), Node->NodePosY);
			}
			if (bInspectPins)
			{
				for (const UEdGraphPin* Pin : Node->Pins)
				{
					if (!Pin) continue;
					for (const UEdGraphPin* Other : Pin->LinkedTo)
					{
						const UEdGraphNode* Owner = Other ? Other->GetOwningNode() : nullptr;
						if (Mode == TEXT("layout"))
						{
							if (InGraph.Contains(Owner)) Neighbors.Add(MakeShared<FJsonValueString>(NodeId(*Owner)));
							continue;
						}
						const TCHAR* Issue = !InGraph.Contains(Owner) ? TEXT("outside_graph")
							: Other->Direction == Pin->Direction ? TEXT("same_direction")
							: !Other->LinkedTo.Contains(Pin) ? TEXT("one_way") : nullptr;
						const bool bBoundary = Mode == TEXT("transfer") && Owner && !Ids.Contains(Owner->NodeGuid);
						if (!Issue && !bBoundary) continue;
						const auto Wire = MakeShared<FJsonObject>();
						Wire->SetObjectField(TEXT("from"), PinRef(*Pin));
						if (Owner) Wire->SetObjectField(TEXT("to"), PinRef(*Other));
						if (Issue)
						{
							Wire->SetStringField(TEXT("issue"), Issue);
							Issues.Add(MakeShared<FJsonValueObject>(Wire));
						}
						if (bBoundary) Boundary.Add(MakeShared<FJsonValueObject>(Wire));
					}
				}
			}
			if (Mode == TEXT("layout"))
			{
				if (!Neighbors.IsEmpty()) Position->SetArrayField(TEXT("neighbors"), MoveTemp(Neighbors));
				Positions.Add(MakeShared<FJsonValueObject>(Position));
			}
		}
		if (!Ids.IsEmpty() && Mode != TEXT("layout") && Count != Ids.Num())
			return BlueprintToolError(TEXT("node_not_found"), TEXT("At least one GUID is absent from the source graph."));
		Row->SetNumberField(TEXT("nodes"), Count);
		if (Mode == TEXT("links") || Mode == TEXT("transfer"))
		{
			Row->SetNumberField(TEXT("broken"), Issues.Num());
			if (!Issues.IsEmpty()) Row->SetArrayField(TEXT("issues"), MoveTemp(Issues));
		}
		if (Mode == TEXT("layout")) Row->SetArrayField(TEXT("positions"), MoveTemp(Positions));
		if (Mode == TEXT("transfer"))
		{
			Row->SetArrayField(TEXT("selected"), MoveTemp(Selected));
			Row->SetArrayField(TEXT("boundary"), MoveTemp(Boundary));
		}
		if (!ToExport.IsEmpty())
		{
			FString Clipboard;
			FEdGraphUtilities::ExportNodesToText(ToExport, Clipboard);
			if (Target && !FEdGraphUtilities::CanImportNodesFromText(Target, Clipboard))
				return BlueprintToolError(TEXT("clipboard_incompatible"), Target->GetName());
			IFileManager::Get().MakeDirectory(*Directory, true);
			const FString File = Directory / (FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".t3d"));
			if (Clipboard.IsEmpty() || !FFileHelper::SaveStringToFile(Clipboard, *File, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				IFileManager::Get().Delete(*File);
				for (const FString& Written : WrittenFiles) IFileManager::Get().Delete(*Written);
				return BlueprintToolError(TEXT("clipboard_write_failed"), File);
			}
			WrittenFiles.Add(File);
			Row->SetStringField(TEXT("file"), File);
		}
		Rows.Add(MakeShared<FJsonValueObject>(Row));
	}
	Result->SetArrayField(TEXT("graphs"), MoveTemp(Rows));
	return MCPResponse::Ok(Result);
}

namespace
{
	TSharedRef<FJsonObject> ApplyLayoutReroutes(UBlueprint& Blueprint, UEdGraph& Graph,
		const TArray<TSharedPtr<FJsonValue>>& Entries)
	{
		struct FRoute
		{
			UEdGraphPin* Output;
			UEdGraphPin* Input;
			TArray<FIntPoint> Points;
		};
		TMap<FGuid, UEdGraphNode*> Nodes;
		for (UEdGraphNode* Node : Graph.Nodes)
		{
			if (Node) Nodes.Add(Node->NodeGuid, Node);
		}
		const auto Resolve = [&Nodes](const TArray<TSharedPtr<FJsonValue>>& Wire, int32 At) -> UEdGraphPin*
		{
			FString NodeText, PinText;
			FGuid NodeId, PinId;
			if (!Wire[At]->TryGetString(NodeText) || !Wire[At + 1]->TryGetString(PinText)
				|| !FGuid::Parse(NodeText, NodeId) || !FGuid::Parse(PinText, PinId)) return nullptr;
			const auto* Node = Nodes.FindRef(NodeId);
			return Node ? Node->FindPinById(PinId) : nullptr;
		};
		TArray<FRoute> Routes;
		if (Entries.IsEmpty() || Entries.Num() > 8)
			return BlueprintToolError(TEXT("invalid_reroutes"), TEXT("Provide one to eight proposed wires"));
		for (const auto& Entry : Entries)
		{
			const TSharedPtr<FJsonObject>* Object = nullptr;
			const TArray<TSharedPtr<FJsonValue>> *Wire = nullptr, *Points = nullptr;
			if (!Entry->TryGetObject(Object) || !(*Object)->TryGetArrayField(TEXT("wire"), Wire) || Wire->Num() != 4
				|| !(*Object)->TryGetArrayField(TEXT("points"), Points) || Points->IsEmpty() || Points->Num() > 4)
				return BlueprintToolError(TEXT("invalid_reroute"), TEXT("Provide a four-GUID wire and one to four positions"));
			auto* Output = Resolve(*Wire, 0);
			auto* Input = Resolve(*Wire, 2);
			if (!Output || !Input || Output->Direction != EGPD_Output || Input->Direction != EGPD_Input
				|| !Output->LinkedTo.Contains(Input) || Routes.ContainsByPredicate([Output, Input](const FRoute& Route)
					{ return Route.Output == Output && Route.Input == Input; }))
				return BlueprintToolError(TEXT("layout_conflict"), TEXT("An original wire is missing or repeated"));
			auto& Route = Routes.Add_GetRef({ Output, Input, {} });
			for (const auto& Point : *Points)
			{
				const TArray<TSharedPtr<FJsonValue>>* Pair = nullptr;
				double X = 0, Y = 0;
				if (!Point->TryGetArray(Pair) || Pair->Num() != 2 || !(*Pair)[0]->TryGetNumber(X)
					|| !(*Pair)[1]->TryGetNumber(Y) || !FMath::IsFinite(X) || !FMath::IsFinite(Y)
					|| FMath::Abs(X) > 1000000 || FMath::Abs(Y) > 1000000)
					return BlueprintToolError(TEXT("invalid_reroute_position"), TEXT("Expected finite graph coordinates"));
				Route.Points.Emplace(FMath::RoundToInt(X), FMath::RoundToInt(Y));
			}
		}
		FMCPBlueprintEdit Edit;
		if (!Edit.Begin(NSLOCTEXT("K2Workbench", "LayoutReroutes", "MCP: Add Blueprint Reroutes")))
			return BlueprintToolError(TEXT("blueprint_not_editable"), TEXT("Finish PIE and other transactions first"));
		Edit.Modify(Blueprint);
		Graph.Modify();
		const auto* Schema = Graph.GetSchema();
		const auto Connect = [Schema](UEdGraphPin* A, UEdGraphPin* B)
		{
			return Schema->CanCreateConnection(A, B).Response == CONNECT_RESPONSE_MAKE && Schema->TryCreateConnection(A, B);
		};
		const auto Result = MakeShared<FJsonObject>();
		int32 Added = 0;
		for (const auto& Route : Routes)
		{
			Route.Output->GetOwningNode()->Modify();
			Route.Input->GetOwningNode()->Modify();
			Route.Output->BreakLinkTo(Route.Input);
			auto* Previous = Route.Output;
			for (const auto& Pos : Route.Points)
			{
				auto* Knot = NewObject<UK2Node_Knot>(&Graph, NAME_None, RF_Transactional);
				Knot->NodePosX = Pos.X;
				Knot->NodePosY = Pos.Y;
				Knot->CreateNewGuid();
				Graph.AddNode(Knot, false, false);
				Knot->AllocateDefaultPins();
				if (!Connect(Previous, Knot->GetInputPin()))
				{
					Result->SetBoolField(TEXT("rolledBack"), Edit.RollBack());
					return MCPResponse::Fail(Result, TEXT("reroute_connection_refused"), TEXT("Unreal refused the path without breaking another connection"));
				}
				Previous = Knot->GetOutputPin();
				++Added;
			}
			if (!Connect(Previous, Route.Input))
			{
				Result->SetBoolField(TEXT("rolledBack"), Edit.RollBack());
				return MCPResponse::Fail(Result, TEXT("reroute_connection_refused"), TEXT("Unreal refused the original consumer connection"));
			}
		}
		FBlueprintEditorUtils::MarkBlueprintAsModified(&Blueprint);
		Graph.NotifyGraphChanged();
		Edit.Commit();
		Result->SetNumberField(TEXT("reroutesAdded"), Added);
		Result->SetBoolField(TEXT("changed"), true);
		return MCPResponse::Ok(Result);
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleLayoutSelection(const TSharedPtr<FJsonObject>& Params)
{
	FString Asset, Name, Error;
	const TArray<TSharedPtr<FJsonValue>>* Moves = nullptr;
	if (!Params || !Params->TryGetStringField(TEXT("path"), Asset) || !Params->TryGetStringField(TEXT("graph"), Name)
		|| !Params->TryGetArrayField(TEXT("moves"), Moves))
		return BlueprintToolError(TEXT("invalid_layout"), TEXT("Provide asset, graph and moves."));
	UBlueprint* Blueprint = LoadBlueprintByPath(Asset, Error);
	if (!Blueprint) return BlueprintToolError(TEXT("blueprint_not_found"), Error);
	UEdGraph* Graph = FindGraphByName(Blueprint, Name, Error);
	if (!Graph) return BlueprintToolError(TEXT("graph_not_found"), Error);
	FString ExpectedRevision;
	if (Params->HasField(TEXT("revision"))
		&& (!Params->TryGetStringField(TEXT("revision"), ExpectedRevision) || ExpectedRevision != LayoutRevision(*Graph)))
	{
		return BlueprintToolError(TEXT("layout_conflict"), TEXT("The graph changed after the layout was previewed."));
	}
	if (Params->HasField(TEXT("reroutes")))
	{
		const TArray<TSharedPtr<FJsonValue>>* Reroutes = nullptr;
		if (ExpectedRevision.IsEmpty() || !Moves->IsEmpty() || !Params->TryGetArrayField(TEXT("reroutes"), Reroutes))
			return BlueprintToolError(TEXT("invalid_reroute_plan"), TEXT("Apply a current reroute preview without positional edits"));
		return ApplyLayoutReroutes(*Blueprint, *Graph, *Reroutes);
	}

	TMap<FString, UEdGraphNode*> Nodes;
	for (UEdGraphNode* Node : Graph->Nodes)
		if (Node) Nodes.Add(NodeId(*Node), Node);
	TMap<UEdGraphNode*, FIntPoint> Pending;
	for (const auto& Value : *Moves)
	{
		const TSharedPtr<FJsonObject>* Move = nullptr;
		FString Id;
		int32 X = 0, Y = 0, BeforeX = 0, BeforeY = 0;
		if (!Value->TryGetObject(Move) || !(*Move)->TryGetStringField(TEXT("id"), Id)
			|| !(*Move)->TryGetNumberField(TEXT("x"), X) || !(*Move)->TryGetNumberField(TEXT("y"), Y)
			|| !(*Move)->TryGetNumberField(TEXT("beforeX"), BeforeX) || !(*Move)->TryGetNumberField(TEXT("beforeY"), BeforeY))
			return BlueprintToolError(TEXT("invalid_move"), Id);
		UEdGraphNode* Node = Nodes.FindRef(Id);
		if (!Node || Pending.Contains(Node)) return BlueprintToolError(TEXT("invalid_move_node"), Id);
		if (Node->NodePosX != BeforeX || Node->NodePosY != BeforeY) return BlueprintToolError(TEXT("layout_conflict"), Id);
		Pending.Add(Node, FIntPoint(X, Y));
	}
	int32 Moved = 0;
	if (!Pending.IsEmpty())
	{
		const FScopedTransaction Transaction(NSLOCTEXT("K2Workbench", "LayoutSelection", "MCP: Arrange Selected Nodes"));
		Graph->Modify();
		for (const auto& Pair : Pending)
		{
			UEdGraphNode* Node = Pair.Key;
			if (Node->NodePosX == Pair.Value.X && Node->NodePosY == Pair.Value.Y) continue;
			Node->Modify();
			Node->NodePosX = Pair.Value.X;
			Node->NodePosY = Pair.Value.Y;
			++Moved;
		}
		if (Moved)
		{
			FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
			Graph->NotifyGraphChanged();
		}
	}
	const auto Result = MakeShared<FJsonObject>();
	for (const auto& Pair : Pending)
		if (Pair.Key->NodePosX != Pair.Value.X || Pair.Key->NodePosY != Pair.Value.Y)
			return BlueprintToolError(TEXT("layout_verification_failed"), NodeId(*Pair.Key));
	Result->SetNumberField(TEXT("moved"), Moved);
	Result->SetBoolField(TEXT("changed"), Moved > 0);
	return MCPResponse::Ok(Result);
}
