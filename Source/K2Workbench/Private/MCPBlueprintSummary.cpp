#include "MCPCommandHandler.h"

#include "BlueprintPatch.h"
#include "Dom/JsonValue.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphNode_Comment.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CustomEvent.h"
#include "MCPNodeAddress.h"
#include "MCPResponse.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"

namespace
{
	using MCPNodeAddress::MakeNodeId;
	using MCPNodeAddress::MakeShortNodeId;

	FString CompactWorkbenchSearch(const FString& Value)
	{
		FString Compact;
		Compact.Reserve(Value.Len());
		for (const TCHAR Char : Value)
		{
			if (!FChar::IsWhitespace(Char))
			{
				Compact.AppendChar(FChar::ToLower(Char));
			}
		}
		return Compact;
	}
}

struct FMCPCommandHandler::FBlueprintSummaryOptions
{
	FString Path;
	FString GraphName;
	FString Match;
	bool bWithPinValues = false;
	bool bWithObjectNames = false;
	bool bWithFunctionIdentity = false;
	bool bCanonicalIds = false;
	bool bWithLinks = true;
};

TSharedRef<FJsonObject> FMCPCommandHandler::HandleReadWorkbenchBlueprint(const TSharedPtr<FJsonObject>& Params)
{
	FBlueprintSummaryOptions Options;
	FString File, Source;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("graphName"), Options.GraphName))
	{
		return MCPResponse::Error(TEXT("missing_param: graphName"));
	}
	Params->TryGetStringField(TEXT("path"), Options.Path);
	Params->TryGetStringField(TEXT("file"), File);
	Params->TryGetStringField(TEXT("source"), Source);
	if (Source != TEXT("auto") && Source != TEXT("disk") && Source != TEXT("live"))
	{
		return MCPResponse::Error(TEXT("invalid_source: expected auto, disk or live"));
	}

	FString PackageName;
	if (File.IsEmpty())
	{
		PackageName = FPackageName::ObjectPathToPackageName(Options.Path);
		if (!FPackageName::IsValidLongPackageName(PackageName, /*bIncludeReadOnlyRoots=*/true))
		{
			return MCPResponse::Error(TEXT("invalid_path: expected a mounted Unreal asset path"));
		}
	}
	else if (!FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
	{
		if (Source == TEXT("live"))
		{
			return MCPResponse::Error(TEXT("invalid_path: file is outside the editor's mounted content"));
		}
		PackageName.Reset();
	}

	const bool bSaved = File.IsEmpty()
		? FPackageName::DoesPackageExist(PackageName, &File, /*bAllowTextFormats=*/false)
		: FPaths::FileExists(File);
	if (Source != TEXT("disk") && !PackageName.IsEmpty())
	{
		if (Options.Path.IsEmpty())
		{
			Options.Path = PackageName + TEXT(".") + FPackageName::GetLongPackageAssetName(PackageName);
		}
		Options.bWithPinValues = true;
		Options.bWithObjectNames = true;
		Options.bCanonicalIds = true;
		FString Fields;
		if (Params->TryGetStringField(TEXT("fields"), Fields))
		{
			if (Fields != TEXT("nodes") && Fields != TEXT("links") && Fields != TEXT("values"))
			{
				return MCPResponse::Error(TEXT("invalid_fields: expected nodes, links or values"));
			}
			Options.bWithLinks = Fields == TEXT("links");
			Options.bWithPinValues = Fields == TEXT("values");
		}
		Params->TryGetStringField(TEXT("match"), Options.Match);
		Options.Match.TrimStartAndEndInline();

		FString Error;
		const TSharedPtr<FJsonObject> Summary = ReadBlueprintGraphSummary(Options, Error);
		if (!Summary)
		{
			return MCPResponse::Error(Error);
		}
		Summary->SetStringField(TEXT("source"), TEXT("live"));
		Summary->SetStringField(TEXT("assetKey"), FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()) + PackageName);
		if (bSaved)
		{
			Summary->SetStringField(TEXT("file"), FPaths::ConvertRelativePathToFull(File));
		}
		return MCPResponse::Ok(Summary.ToSharedRef());
	}
	if (!bSaved)
	{
		return MCPResponse::Error(TEXT("asset_not_saved: no saved package exists at this path"));
	}
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("source"), TEXT("disk"));
	Result->SetStringField(TEXT("file"), FPaths::ConvertRelativePathToFull(File));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleReadBlueprintGraphSummary(const TSharedPtr<FJsonObject>& Params)
{
	FBlueprintSummaryOptions Options;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Options.Path) ||
		!Params->TryGetStringField(TEXT("graphName"), Options.GraphName))
	{
		return MCPResponse::Error(TEXT("missing_param: path and graphName are required"));
	}

	Params->TryGetBoolField(TEXT("withPinValues"), Options.bWithPinValues);
	Params->TryGetBoolField(TEXT("withObjectNames"), Options.bWithObjectNames);
	Params->TryGetBoolField(TEXT("withFunctionIdentity"), Options.bWithFunctionIdentity);
	Params->TryGetBoolField(TEXT("workbenchView"), Options.bCanonicalIds);
	if (Options.bCanonicalIds)
	{
		FString Fields;
		Params->TryGetStringField(TEXT("workbenchFields"), Fields);
		Options.bWithLinks = Fields.IsEmpty() || Fields == TEXT("links");
		Params->TryGetStringField(TEXT("match"), Options.Match);
		Options.Match.TrimStartAndEndInline();
	}

	FString Error;
	const TSharedPtr<FJsonObject> Summary = ReadBlueprintGraphSummary(Options, Error);
	return Summary ? MCPResponse::Ok(Summary.ToSharedRef()) : MCPResponse::Error(Error);
}

TSharedPtr<FJsonObject> FMCPCommandHandler::ReadBlueprintGraphSummary(const FBlueprintSummaryOptions& Options, FString& OutError)
{
	UBlueprint* Blueprint = LoadBlueprintByPath(Options.Path, OutError);
	if (!Blueprint)
	{
		return nullptr;
	}

	UEdGraph* TargetGraph = FindGraphByName(Blueprint, Options.GraphName, OutError);
	if (!TargetGraph)
	{
		return nullptr;
	}

	// Keep IDs as short as the graph's GUIDs allow. Workbench also handles missing and duplicate GUIDs.
	const int32 LegacyIdLength = Options.bCanonicalIds ? 0 : MCPNodeAddress::UniqueIdLength(TargetGraph->Nodes);
	const auto WorkbenchIds = Options.bCanonicalIds ? MCPNodeAddress::CanonicalIds(TargetGraph->Nodes) : TMap<const UEdGraphNode*, FString>();
	const auto NodeId = [&](const UEdGraphNode* Node)
	{
		if (const auto* Id = WorkbenchIds.Find(Node))
		{
			return *Id;
		}
		return MakeShortNodeId(Node, Options.bCanonicalIds ? 8 : LegacyIdLength);
	};

	TArray<FString> Terms;
	TSet<FString> NodeNames;
	if (Options.bCanonicalIds)
	{
		if (!Options.Match.IsEmpty() && Options.Match != TEXT("*"))
		{
			Options.Match.ParseIntoArray(Terms, TEXT(","), false);
			for (FString& Term : Terms)
			{
				Term.TrimStartAndEndInline();
				Term.ToLowerInline();
				if (Term.IsEmpty())
				{
					OutError = TEXT("invalid_match: give a node name or title between commas");
					return nullptr;
				}
			}
			for (const UEdGraphNode* Node : TargetGraph->Nodes)
			{
				if (Node)
				{
					NodeNames.Add(Node->GetName().ToLower());
				}
			}
		}
	}

	TArray<TSharedPtr<FJsonValue>> NodeArray;
	for (UEdGraphNode* Node : TargetGraph->Nodes)
	{
		if (!Node)
		{
			continue;
		}

		const FString Title = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		if (!Terms.IsEmpty())
		{
			const FString Name = Node->GetName().ToLower();
			const FString SearchName = CompactWorkbenchSearch(Name);
			const FString SearchTitle = CompactWorkbenchSearch(Title);
			const FString SearchClass = CompactWorkbenchSearch(Node->GetClass()->GetName());
			const FString Guid = MakeNodeId(Node);
			const bool bMatches = Terms.ContainsByPredicate([&](const FString& Term)
			{
				if (NodeNames.Contains(Term))
				{
					return Name == Term;
				}
				const FString Compact = CompactWorkbenchSearch(Term);
				return (Term.Len() >= 8 && Guid.StartsWith(Term, ESearchCase::IgnoreCase))
					|| SearchName.Contains(Compact) || SearchTitle.Contains(Compact) || SearchClass.Contains(Compact);
			});
			if (!bMatches)
			{
				continue;
			}
		}
		TSharedRef<FJsonObject> NodeSummary = MakeShared<FJsonObject>();
		NodeSummary->SetStringField(TEXT("id"), NodeId(Node));
		if (Options.bWithObjectNames)
		{
			NodeSummary->SetStringField(TEXT("name"), Node->GetName());
		}
		// Placeholder events are visible in Unreal but do not participate in execution.
		if (Node->IsAutomaticallyPlacedGhostNode())
		{
			NodeSummary->SetBoolField(TEXT("ghost"), true);
		}
		NodeSummary->SetStringField(TEXT("type"), Node->GetClass()->GetName());
		NodeSummary->SetStringField(TEXT("title"), Title);
		if (Options.bWithFunctionIdentity)
		{
			if (const auto* Call = Cast<UK2Node_CallFunction>(Node))
			{
				if (const auto* Function = Call->GetTargetFunction())
				{
					NodeSummary->SetStringField(TEXT("functionName"), Function->GetName());
					if (const auto* Owner = Function->GetOwnerClass(); Owner && !Call->FunctionReference.IsSelfContext())
					{
						NodeSummary->SetStringField(TEXT("functionOwner"), Owner->GetPathName());
					}
				}
			}
		}

		NodeSummary->SetNumberField(TEXT("x"), Node->NodePosX);
		NodeSummary->SetNumberField(TEXT("y"), Node->NodePosY);

		if (const UEdGraphNode_Comment* CommentNode = Cast<UEdGraphNode_Comment>(Node))
		{
			NodeSummary->SetNumberField(TEXT("width"), CommentNode->NodeWidth);
			NodeSummary->SetNumberField(TEXT("height"), CommentNode->NodeHeight);

			NodeSummary->SetStringField(TEXT("text"), Node->NodeComment);

			// A node can be associated with the comment even when it lies outside the rectangle.
			TArray<TSharedPtr<FJsonValue>> Held;
			for (UObject* Under : CommentNode->GetNodesUnderComment())
			{
				if (const UEdGraphNode* HeldNode = Cast<UEdGraphNode>(Under))
				{
					Held.Add(MakeShared<FJsonValueString>(MakeNodeId(HeldNode)));
				}
			}
			if (Held.Num() > 0)
			{
				NodeSummary->SetArrayField(TEXT("holds"), Held);
			}
		}

		if (const UK2Node_CustomEvent* CustomEvent = Cast<UK2Node_CustomEvent>(Node))
		{
			const uint32 Flags = CustomEvent->FunctionFlags;
			if (Flags & FUNC_NetServer)
			{
				NodeSummary->SetStringField(TEXT("runsOn"), TEXT("server"));
			}
			else if (Flags & FUNC_NetMulticast)
			{
				NodeSummary->SetStringField(TEXT("runsOn"), TEXT("all"));
			}
			else if (Flags & FUNC_NetClient)
			{
				NodeSummary->SetStringField(TEXT("runsOn"), TEXT("owningClient"));
			}
		}

		// Connected pins take their value from the wire.
		if (Options.bWithPinValues)
		{
			TSharedRef<FJsonObject> Values = MakeShared<FJsonObject>();
			bool bAny = false;
			for (UEdGraphPin* Pin : Node->Pins)
			{
				if (!Pin || Pin->Direction != EGPD_Input || Pin->LinkedTo.Num() > 0)
				{
					continue;
				}
				if (Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
				{
					continue;
				}
				const bool bIsClassDefault =
					Pin->DefaultObject && Pin->DefaultObject->GetName().StartsWith(TEXT("Default__"));
				const FString Value = (Pin->DefaultObject && !bIsClassDefault)
					? Pin->DefaultObject->GetPathName()
					: Pin->DefaultValue;
				if (Value.IsEmpty())
				{
					continue;
				}
				Values->SetStringField(Pin->PinName.ToString(), Value);
				bAny = true;
			}
			if (bAny)
			{
				NodeSummary->SetObjectField(TEXT("values"), Values);
			}
		}

		if (!Options.bWithLinks)
		{
			NodeArray.Add(MakeShared<FJsonValueObject>(NodeSummary));
			continue;
		}

		// Include only connected pins and their endpoints.
		TArray<TSharedPtr<FJsonValue>> PinArray;
		for (UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin || Pin->LinkedTo.Num() == 0)
			{
				continue;
			}
			TSharedRef<FJsonObject> PinSummary = MakeShared<FJsonObject>();
			PinSummary->SetStringField(TEXT("pin"), Pin->PinName.ToString());
			PinSummary->SetStringField(TEXT("direction"), Pin->Direction == EGPD_Input ? TEXT("in") : TEXT("out"));

			TArray<TSharedPtr<FJsonValue>> Links;
			for (UEdGraphPin* Linked : Pin->LinkedTo)
			{
				if (!Linked || !Linked->GetOwningNode())
				{
					continue;
				}
				TSharedRef<FJsonObject> LinkSummary = MakeShared<FJsonObject>();
				LinkSummary->SetStringField(TEXT("node"), NodeId(Linked->GetOwningNode()));
				LinkSummary->SetStringField(TEXT("pin"), Linked->PinName.ToString());
				Links.Add(MakeShared<FJsonValueObject>(LinkSummary));
			}
			PinSummary->SetArrayField(TEXT("linkedTo"), Links);
			PinArray.Add(MakeShared<FJsonValueObject>(PinSummary));
		}
		NodeSummary->SetArrayField(TEXT("connectedPins"), PinArray);

		NodeArray.Add(MakeShared<FJsonValueObject>(NodeSummary));
	}

	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("path"), Options.Path);
	Result->SetStringField(TEXT("graphName"), Options.GraphName);
	Result->SetArrayField(TEXT("nodes"), NodeArray);
	if (Options.bCanonicalIds)
	{
		Result->SetBoolField(TEXT("canonical"), true);
		const auto* Package = Blueprint->GetOutermost();
		if (!Package->IsDirty())
		{
			const FString File = RustUAsset::ProjectAssetFilename(Package);
			const FString EditBase = File.IsEmpty() ? FString() : RustUAsset::ReadPackageRevision(File);
			if (!EditBase.IsEmpty())
			{
				Result->SetStringField(TEXT("editBase"), EditBase.Left(16));
			}
		}
	}
	return Result;
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleReadBlueprintNodeDetail(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, GraphName, NodeId;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("graphName"), GraphName) ||
		!Params->TryGetStringField(TEXT("nodeId"), NodeId))
	{
		return MCPResponse::Error(TEXT("missing_param: path, graphName and nodeId are required"));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return MCPResponse::Error(LoadError);
	}

	FString GraphError;
	UEdGraph* TargetGraph = FindGraphByName(Blueprint, GraphName, GraphError);
	if (!TargetGraph)
	{
		return MCPResponse::Error(GraphError);
	}

	FString NodeError;
	bool bResolvedByName = false;
	const UEdGraphNode* Node = FindNodeById(TargetGraph, NodeId, NodeError, &bResolvedByName);
	if (!Node)
	{
		return MCPResponse::Error(NodeError);
	}

	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();
	// Preserve an object-name address when the caller supplied one. Legacy indices return a persistent ID.
	Result->SetStringField(TEXT("id"), bResolvedByName || !Node->NodeGuid.IsValid() ? Node->GetName() : MakeNodeId(Node));
	Result->SetStringField(TEXT("type"), Node->GetClass()->GetName());
	Result->SetStringField(TEXT("title"), Node->GetNodeTitle(ENodeTitleType::FullTitle).ToString());
	Result->SetStringField(TEXT("comment"), Node->NodeComment);
	Result->SetBoolField(TEXT("enabled"), Node->IsNodeEnabled());
	Result->SetNumberField(TEXT("x"), Node->NodePosX);
	Result->SetNumberField(TEXT("y"), Node->NodePosY);

	TArray<TSharedPtr<FJsonValue>> PinArray;
	for (UEdGraphPin* Pin : Node->Pins)
	{
		if (!Pin)
		{
			continue;
		}
		TSharedRef<FJsonObject> PinEntry = MakeShared<FJsonObject>();
		PinEntry->SetStringField(TEXT("name"), Pin->PinName.ToString());
		PinEntry->SetStringField(TEXT("direction"), Pin->Direction == EGPD_Input ? TEXT("in") : TEXT("out"));
		PinEntry->SetStringField(TEXT("category"), Pin->PinType.PinCategory.ToString());
		if (Pin->PinType.PinSubCategoryObject.IsValid())
		{
			PinEntry->SetStringField(TEXT("subCategory"), Pin->PinType.PinSubCategoryObject->GetName());
		}
		// Connected pins ignore any previously stored default.
		if (Pin->LinkedTo.Num() == 0)
		{
			// The implicit class default object on a static call does not describe an asset selection.
			const bool bIsClassDefault =
				Pin->DefaultObject && Pin->DefaultObject->GetName().StartsWith(TEXT("Default__"));
			if (Pin->DefaultObject && !bIsClassDefault)
			{
				PinEntry->SetStringField(TEXT("defaultValue"), Pin->DefaultObject->GetPathName());
			}
			else
			{
				PinEntry->SetStringField(TEXT("defaultValue"), Pin->DefaultValue);
			}
		}
		PinEntry->SetBoolField(TEXT("isArray"), Pin->PinType.IsArray());

		TArray<TSharedPtr<FJsonValue>> Links;
		for (UEdGraphPin* Linked : Pin->LinkedTo)
		{
			if (!Linked || !Linked->GetOwningNode())
			{
				continue;
			}
			TSharedRef<FJsonObject> LinkEntry = MakeShared<FJsonObject>();
			LinkEntry->SetStringField(TEXT("node"), MakeNodeId(Linked->GetOwningNode()));
			LinkEntry->SetStringField(TEXT("pin"), Linked->PinName.ToString());
			Links.Add(MakeShared<FJsonValueObject>(LinkEntry));
		}
		PinEntry->SetArrayField(TEXT("linkedTo"), Links);

		PinArray.Add(MakeShared<FJsonValueObject>(PinEntry));
	}
	Result->SetArrayField(TEXT("pins"), PinArray);

	return MCPResponse::Ok(Result);
}
