#include "MCPNodeAddress.h"

#include "Containers/UnrealString.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"

namespace MCPNodeAddress
{
int32 UniqueIdLength(const TArray<UEdGraphNode*>& Nodes)
{
	for (int32 Length = 8; Length < 32; ++Length)
	{
		TSet<FString> Seen;
		bool bUnique = true;
		for (const UEdGraphNode* Node : Nodes)
		{
			if (!Node || !Node->NodeGuid.IsValid())
			{
				continue;
			}
			const FString Prefix = Node->NodeGuid.ToString(EGuidFormats::Digits).Left(Length);
			if (Seen.Contains(Prefix))
			{
				bUnique = false;
				break;
			}
			Seen.Add(Prefix);
		}
		if (bUnique)
		{
			return Length;
		}
	}
	return 32;
}

FString MakeShortNodeId(const UEdGraphNode* Node, int32 Length)
{
	return (Node && Node->NodeGuid.IsValid())
		? Node->NodeGuid.ToString(EGuidFormats::Digits).Left(Length)
		: FString(TEXT("?"));
}

FString MakeNodeId(const UEdGraphNode* Node)
{
	return (Node && Node->NodeGuid.IsValid())
		? Node->NodeGuid.ToString(EGuidFormats::Digits)
		: FString(TEXT("?"));
}

TMap<const UEdGraphNode*, FString> CanonicalIds(const TArray<UEdGraphNode*>& Nodes)
{
	TMap<FGuid, int32> Counts;
	for (const auto* Node : Nodes)
	{
		if (Node && Node->NodeGuid.IsValid())
		{
			++Counts.FindOrAdd(Node->NodeGuid);
		}
	}
	TArray<UEdGraphNode*> Unique;
	for (auto* Node : Nodes)
	{
		if (Node && Counts.FindRef(Node->NodeGuid) == 1)
		{
			Unique.Add(Node);
		}
	}
	const int32 Length = UniqueIdLength(Unique);
	TMap<const UEdGraphNode*, FString> Result;
	for (const auto* Node : Nodes)
	{
		if (Node)
		{
			Result.Add(Node, Counts.FindRef(Node->NodeGuid) == 1 ? MakeShortNodeId(Node, Length) : Node->GetName());
		}
	}
	return Result;
}

UEdGraphNode* Resolve(const UEdGraph& Graph, const FString& Address, EAddressMode Mode,
	FString* OutError, bool* bResolvedByName)
{
	const bool bLegacy = Mode == EAddressMode::Legacy;
	FGuid FullGuid;
	const bool bFullGuid = FGuid::ParseExact(Address, EGuidFormats::Digits, FullGuid);
	const int32 Length = Address.Len();
	bool bPrefix = Length >= (bLegacy ? 1 : 8) && Length < 32;
	if (bPrefix)
	{
		for (const TCHAR Char : Address)
		{
			if (!FChar::IsHexDigit(Char))
			{
				bPrefix = false;
				break;
			}
		}
	}

	const FName ObjectName(*Address, FNAME_Find);
	const bool bEntry = !bLegacy && Address == TEXT("entry");
	const bool bReturn = !bLegacy && Address == TEXT("return");
	TArray<UEdGraphNode*, TInlineAllocator<2>> Matches;
	for (UEdGraphNode* Node : Graph.Nodes)
	{
		if (Node && ((!ObjectName.IsNone() && Node->GetFName() == ObjectName) ||
			(bFullGuid && Node->NodeGuid.IsValid() && Node->NodeGuid == FullGuid) ||
			(bPrefix && Node->NodeGuid.IsValid() && Node->NodeGuid.ToString(EGuidFormats::Digits).StartsWith(Address, ESearchCase::IgnoreCase)) ||
			(bEntry && Node->IsA<UK2Node_FunctionEntry>()) ||
			(bReturn && Node->IsA<UK2Node_FunctionResult>())))
		{
			Matches.Add(Node);
		}
	}

	UEdGraphNode* Resolved = Matches.Num() == 1 ? Matches[0] : nullptr;
	if (Matches.Num() > 1 && bPrefix && Length >= 8 &&
		(ObjectName.IsNone() || !Matches.ContainsByPredicate([ObjectName](const UEdGraphNode* Node)
		{
			return Node->GetFName() == ObjectName;
		})))
	{
		// Duplicated GUIDs are addressed by name, so they do not shadow an emitted short ID.
		TMap<FGuid, int32> Counts;
		for (const UEdGraphNode* Node : Matches)
		{
			++Counts.FindOrAdd(Node->NodeGuid);
		}
		for (UEdGraphNode* Node : Matches)
		{
			if (Counts.FindRef(Node->NodeGuid) == 1)
			{
				if (Resolved)
				{
					Resolved = nullptr;
					break;
				}
				Resolved = Node;
			}
		}
	}

	if (Resolved)
	{
		if (bResolvedByName)
		{
			*bResolvedByName = !ObjectName.IsNone() && Resolved->GetFName() == ObjectName;
		}
		return Resolved;
	}
	if (Matches.Num() > 1 && OutError)
	{
		TArray<FString> FullIds;
		for (const UEdGraphNode* Node : Matches)
		{
			FullIds.Add(MakeNodeId(Node));
		}
		*OutError = FString::Printf(
			TEXT("ambiguous_node_id: '%s' matches %d nodes in this graph (%s). Use more characters."),
			*Address, Matches.Num(), *FString::Join(FullIds, TEXT(", ")));
		return nullptr;
	}
	if (Matches.IsEmpty() && bLegacy && Length > 1 && FChar::ToLower(Address[0]) == TEXT('n'))
	{
		int32 Index = INDEX_NONE;
		if (LexTryParseString(Index, *Address + 1) && Graph.Nodes.IsValidIndex(Index))
		{
			return Graph.Nodes[Index];
		}
	}
	if (OutError)
	{
		*OutError = FString::Printf(TEXT("node_not_found: %s"), *Address);
	}
	return nullptr;
}

}
