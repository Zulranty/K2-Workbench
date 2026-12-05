#pragma once

#include "CoreMinimal.h"
#include "EdGraph/EdGraphPin.h"

class UEdGraph;
class UEdGraphNode;

namespace K2GraphPlacement
{
struct FRemoval
{
	FEdGraphPinReference Source;
	TArray<FEdGraphPinReference, TInlineAllocator<2>> Destinations;
	FIntRect RemovedBounds;
};

FIntPoint Measure(UEdGraphNode& Node);
bool IsBareFunction(const UEdGraph& Graph);
int32 AppendX(UEdGraph& Graph);
void PlaceConnected(UEdGraph& Graph, UEdGraphNode& Node, UEdGraphNode& Anchor, bool bAfter);
TArray<UEdGraphNode*> PlaceInserted(UEdGraph& Graph, UEdGraphPin& Source, UEdGraphPin& Destination, UEdGraphPin& InsertIn, UEdGraphPin& InsertOut);
TOptional<FRemoval> CaptureRemoval(UEdGraphNode& Node);
void CompactRemoval(UEdGraph& Graph, const FRemoval& Removal);
int32 ArrangeNewFunction(UEdGraph& Graph);
}
