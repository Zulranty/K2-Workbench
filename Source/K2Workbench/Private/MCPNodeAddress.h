#pragma once

#include "CoreMinimal.h"

class UEdGraph;
class UEdGraphNode;

namespace MCPNodeAddress
{
	enum class EAddressMode : uint8
	{
		Legacy,
		Patch
	};

	int32 UniqueIdLength(const TArray<UEdGraphNode*>& Nodes);
	FString MakeNodeId(const UEdGraphNode* Node);
	FString MakeShortNodeId(const UEdGraphNode* Node, int32 Length);
	TMap<const UEdGraphNode*, FString> CanonicalIds(const TArray<UEdGraphNode*>& Nodes);

	/** Resolve a GUID or fallback object name with the command family's additional address forms. */
	UEdGraphNode* Resolve(const UEdGraph& Graph, const FString& Address, EAddressMode Mode,
		FString* OutError = nullptr, bool* bResolvedByName = nullptr);
}
