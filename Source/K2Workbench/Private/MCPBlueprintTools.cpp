#include "MCPCommandHandler.h"
#include "MCPResponse.h"

#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraphUtilities.h"
#include "HAL/FileManager.h"
#include "K2Node_Event.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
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
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleBlueprintSnapshot(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Mode, Error;
	if (!Params || !Params->TryGetStringField(TEXT("asset"), Path))
		return BlueprintToolError(TEXT("missing_asset"), TEXT("Provide asset."));
	Params->TryGetStringField(TEXT("mode"), Mode);
	if (Mode.IsEmpty()) Mode = TEXT("inventory");
	if (Mode != TEXT("inventory") && Mode != TEXT("links") && Mode != TEXT("export") && Mode != TEXT("transfer") && Mode != TEXT("layout"))
		return BlueprintToolError(TEXT("invalid_mode"), Mode);
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, Error);
	if (!Blueprint) return BlueprintToolError(TEXT("blueprint_not_found"), Error);

	TArray<UEdGraph*> Graphs;
	TArray<FString> Names;
	TSet<FGuid> Ids;
	if (!ParseNodeIds(*Params, Ids) || (Params->HasField(TEXT("graphs"))
		&& !Params->TryGetStringArrayField(TEXT("graphs"), Names)))
		return BlueprintToolError(TEXT("invalid_selection"), TEXT("Use graph names and unique full node GUIDs."));
	if ((!Ids.IsEmpty() || Mode == TEXT("transfer") || Mode == TEXT("layout")) && Names.Num() != 1)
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
