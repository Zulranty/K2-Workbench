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

struct FWire
{
	FEdGraphPinReference Source;
	FEdGraphPinReference Destination;
};

FIntPoint Measure(UEdGraphNode& Node, TMap<const UEdGraphPin*, FIntPoint>* PinOffsets = nullptr);
bool IsBareFunction(const UEdGraph& Graph);
int32 AppendX(UEdGraph& Graph);
TArray<UEdGraphNode*> PlaceInserted(UEdGraph& Graph, UEdGraphPin& Source, UEdGraphPin& Destination,
	UEdGraphPin& InsertIn, UEdGraphPin& InsertOut, const TSet<UEdGraphNode*>& Pending = {});
int32 PlaceRewired(UEdGraph& Graph, TConstArrayView<FWire> RemovedWires, TSet<UEdGraphNode*>& Pending);
int32 PlaceNearConnections(UEdGraph& Graph, TSet<UEdGraphNode*>& Pending);
TOptional<FRemoval> CaptureRemoval(UEdGraphNode& Node);
void CompactRemoval(UEdGraph& Graph, const FRemoval& Removal);
int32 ArrangeNewFunction(UEdGraph& Graph);
}
