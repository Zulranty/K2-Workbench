#include "MCPGraphPlacement.h"

#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraphNode_Comment.h"
#include "EdGraphSchema_K2.h"
#include "Framework/Application/SlateApplication.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_Knot.h"
#include "Misc/App.h"
#include "NodeFactory.h"
#include "SGraphNode.h"

namespace K2GraphPlacement
{
namespace
{
constexpr int32 Gap = 48;
constexpr int32 MinimumGap = 16;
constexpr int32 MaxCompactGap = 128;

bool IsExec(const UEdGraphPin& Pin)
{
	return Pin.PinType.PinCategory == UEdGraphSchema_K2::PC_Exec;
}

bool IsBox(const UEdGraphNode* Node)
{
	// Comments enclose other nodes by design and retain their authored positions.
	return Node && !Node->IsA<UEdGraphNode_Comment>();
}

bool SameBand(const FIntRect& A, const FIntRect& B, int32 Margin = MinimumGap)
{
	return A.Min.Y < B.Max.Y + Margin && B.Min.Y < A.Max.Y + Margin;
}

bool Overlap(const FIntRect& A, const FIntRect& B)
{
	return SameBand(A, B) && A.Min.X < B.Max.X + MinimumGap && B.Min.X < A.Max.X + MinimumGap;
}

bool Move(UEdGraphNode& Node, FIntPoint Position)
{
	if (Node.NodePosX != Position.X || Node.NodePosY != Position.Y)
	{
		Node.Modify();
		Node.NodePosX = Position.X;
		Node.NodePosY = Position.Y;
		return true;
	}
	return false;
}

FIntPoint Position(const UEdGraphNode& Node)
{
	return FIntPoint(Node.NodePosX, Node.NodePosY);
}

struct FBoxes
{
	TMap<UEdGraphNode*, FIntPoint> Sizes;

	FIntPoint Size(UEdGraphNode& Node)
	{
		if (const FIntPoint* Existing = Sizes.Find(&Node)) return *Existing;
		return Sizes.Add(&Node, Measure(Node));
	}

	FIntRect Rect(UEdGraphNode& Node)
	{
		const FIntPoint Origin = Position(Node);
		return FIntRect(Origin, Origin + Size(Node));
	}

	TArray<FIntRect> Obstacles(const UEdGraph& Graph, const TSet<UEdGraphNode*>& Exclude)
	{
		TArray<FIntRect> Result;
		for (UEdGraphNode* Node : Graph.Nodes)
		{
			if (IsBox(Node) && !Exclude.Contains(Node)) Result.Add(Rect(*Node));
		}
		return Result;
	}
};

FIntPoint FindSlot(FIntPoint Point, FIntPoint Size, const TArray<FIntRect>& Obstacles, bool bRight)
{
	for (;;)
	{
		const FIntRect Candidate(Point, Point + Size);
		FIntPoint Next = Point;
		for (const FIntRect& Box : Obstacles)
		{
			if (!Overlap(Candidate, Box)) continue;
			if (bRight) Next.X = FMath::Max(Next.X, Box.Max.X + MinimumGap);
			else Next.Y = FMath::Max(Next.Y, Box.Max.Y + Gap);
		}
		if (Next == Point) return Point;
		Point = Next;
	}
}

TArray<UEdGraphNode*> NextNodes(const UEdGraphNode& Node, bool bExecOnly)
{
	TArray<UEdGraphNode*> Result;
	for (const UEdGraphPin* Pin : Node.Pins)
	{
		if (!Pin || Pin->Direction != EGPD_Output || (bExecOnly && !IsExec(*Pin))) continue;
		for (const UEdGraphPin* Linked : Pin->LinkedTo)
		{
			UEdGraphNode* Owner = Linked ? Linked->GetOwningNode() : nullptr;
			if (IsBox(Owner) && Owner->GetGraph() == Node.GetGraph()) Result.AddUnique(Owner);
		}
	}
	return Result;
}

bool PureFeeder(const UEdGraphNode& Node, const TSet<UEdGraphNode*>& Tail)
{
	for (const UEdGraphPin* Pin : Node.Pins)
	{
		if (!Pin) continue;
		if (IsExec(*Pin)) return false;
		if (Pin->Direction == EGPD_Output && Pin->LinkedTo.ContainsByPredicate([&](const UEdGraphPin* Other)
		{
			return !Other || !Tail.Contains(Other->GetOwningNode());
		})) return false;
	}
	return true;
}

TSet<UEdGraphNode*> CollectTail(TConstArrayView<UEdGraphNode*> Starts, const TSet<UEdGraphNode*>& Exclude, bool bExecOnly)
{
	const UEdGraph* Graph = Starts[0]->GetGraph();
	TSet<UEdGraphNode*> Tail;
	TArray<UEdGraphNode*> Queue(Starts);
	for (UEdGraphNode* Node : Starts) Tail.Add(Node);
	for (int32 Index = 0; Index < Queue.Num(); ++Index)
	{
		for (UEdGraphNode* Node : NextNodes(*Queue[Index], bExecOnly))
		{
			if (Exclude.Contains(Node) || Tail.Contains(Node)) continue;
			Tail.Add(Node);
			Queue.Add(Node);
		}
	}
	// Follow inputs only when all consumers move with the branch.
	for (int32 Index = 0; Index < Queue.Num(); ++Index)
	{
		for (const UEdGraphPin* Pin : Queue[Index]->Pins)
		{
			if (!Pin || Pin->Direction != EGPD_Input || IsExec(*Pin)) continue;
			for (const UEdGraphPin* Linked : Pin->LinkedTo)
			{
				UEdGraphNode* Owner = Linked ? Linked->GetOwningNode() : nullptr;
				if (IsBox(Owner) && Owner->GetGraph() == Graph && !Exclude.Contains(Owner)
					&& !Tail.Contains(Owner) && PureFeeder(*Owner, Tail))
				{
					Tail.Add(Owner);
					Queue.Add(Owner);
				}
			}
		}
	}
	return Tail;
}

void ShiftTail(const TSet<UEdGraphNode*>& Tail, int32 Offset)
{
	if (Offset == 0) return;
	for (UEdGraphNode* Node : Tail)
	{
		Move(*Node, Position(*Node) + FIntPoint(Offset, 0));
	}
}

int32 RightwardClearance(const TArray<FIntRect>& Moving, const TArray<FIntRect>& Fixed, int32 Offset)
{
	for (;;)
	{
		int32 Next = Offset;
		const FIntPoint Delta(Offset, 0);
		for (const FIntRect& Box : Moving)
		{
			const FIntRect Candidate(Box.Min + Delta, Box.Max + Delta);
			for (const FIntRect& Obstacle : Fixed)
			{
				if (Overlap(Candidate, Obstacle)) Next = FMath::Max(Next, Obstacle.Max.X + MinimumGap - Box.Min.X);
			}
		}
		if (Next == Offset) return Offset;
		Offset = Next;
	}
}

TArray<UEdGraphPin*, TInlineAllocator<2>> NeighborPins(const UEdGraphNode& Node, EEdGraphPinDirection Direction, bool bExec)
{
	TArray<UEdGraphPin*, TInlineAllocator<2>> Result;
	for (const UEdGraphPin* Pin : Node.Pins)
	{
		if (!Pin || Pin->Direction != Direction || IsExec(*Pin) != bExec) continue;
		for (UEdGraphPin* Other : Pin->LinkedTo)
		{
			if (Other) Result.Add(Other);
		}
	}
	return Result;
}
}

FIntPoint Measure(UEdGraphNode& Node)
{
	if (FApp::CanEverRender() && FSlateApplication::IsInitialized())
	{
		if (const auto Widget = FNodeFactory::CreateNodeWidget(&Node))
		{
			Widget->SlatePrepass(1.0f);
			const FVector2D Size = Widget->GetDesiredSize();
			if (Size.X > 0 && Size.Y > 0) return FIntPoint(FMath::CeilToInt(Size.X), FMath::CeilToInt(Size.Y));
		}
	}
	if (Node.IsA<UK2Node_Knot>()) return FIntPoint(42, 24);
	int32 Inputs = 0;
	int32 Outputs = 0;
	int32 PinLabel = 0;
	for (const UEdGraphPin* Pin : Node.Pins)
	{
		if (!Pin || Pin->bHidden) continue;
		if (Pin->Direction == EGPD_Input) ++Inputs;
		else ++Outputs;
		PinLabel = FMath::Max(PinLabel, static_cast<int32>(Pin->PinName.GetStringLength()));
	}
	const int32 TitleWidth = 48 + 9 * Node.GetNodeTitle(ENodeTitleType::ListView).ToString().Len();
	return FIntPoint(FMath::Max3(160, TitleWidth, 96 + 18 * PinLabel), 64 + 24 * FMath::Max(Inputs, Outputs));
}

bool IsBareFunction(const UEdGraph& Graph)
{
	return Graph.Nodes.ContainsByPredicate([](const UEdGraphNode* Node)
	{
		return Node && Node->IsA<UK2Node_FunctionEntry>();
	}) && !Graph.Nodes.ContainsByPredicate([](const UEdGraphNode* Node)
	{
		return Node && !Node->IsA<UK2Node_FunctionEntry>() && !Node->IsA<UK2Node_FunctionResult>();
	});
}

int32 AppendX(UEdGraph& Graph)
{
	FBoxes Boxes;
	int32 Right = 0;
	for (UEdGraphNode* Node : Graph.Nodes)
	{
		if (IsBox(Node)) Right = FMath::Max(Right, Boxes.Rect(*Node).Max.X + Gap);
	}
	return Right;
}

void PlaceConnected(UEdGraph& Graph, UEdGraphNode& Node, UEdGraphNode& Anchor, bool bAfter)
{
	FBoxes Boxes;
	const FIntPoint Size = Boxes.Size(Node);
	const int32 X = bAfter ? Boxes.Rect(Anchor).Max.X + Gap : Anchor.NodePosX - Gap - Size.X;
	Move(Node, FindSlot(FIntPoint(X, Anchor.NodePosY), Size, Boxes.Obstacles(Graph, {&Node}), false));
}

TArray<UEdGraphNode*> PlaceInserted(UEdGraph& Graph, UEdGraphPin& Source, UEdGraphPin& Destination, UEdGraphPin& InsertIn, UEdGraphPin& InsertOut)
{
	UEdGraphNode* Before = Source.GetOwningNode();
	UEdGraphNode* After = Destination.GetOwningNode();
	UEdGraphNode* Last = InsertOut.GetOwningNode();
	const bool bExec = IsExec(Source);
	TArray<UEdGraphNode*> Strip;
	TSet<UEdGraphNode*> StripSet;
	for (UEdGraphNode* Node = InsertIn.GetOwningNode(); Node != Before && Node != After && !StripSet.Contains(Node);)
	{
		Strip.Add(Node);
		StripSet.Add(Node);
		if (Node == Last) break;
		const auto Next = NextNodes(*Node, bExec);
		if (Next.Num() != 1) return {};
		Node = Next[0];
	}
	if (!StripSet.Contains(Last)) return {};

	FBoxes Boxes;
	FIntPoint Size(0, 0);
	for (UEdGraphNode* Node : Strip)
	{
		const FIntPoint NodeSize = Boxes.Size(*Node);
		Size.X += NodeSize.X + Gap;
		Size.Y = FMath::Max(Size.Y, NodeSize.Y);
	}
	Size.X -= Gap;
	const int32 Left = Boxes.Rect(*Before).Max.X;
	const auto Existing = Boxes.Obstacles(Graph, StripSet);
	FIntPoint Slot = FindSlot(FIntPoint(Left + Gap, Before->NodePosY), Size, Existing, true);
	if (Slot.X + Size.X + MinimumGap > After->NodePosX)
	{
		Slot = FindSlot(FIntPoint(Left + MinimumGap, Before->NodePosY), Size, Existing, true);
	}
	if (Slot.X + Size.X + MinimumGap > After->NodePosX)
	{
		if (After->NodePosX <= Before->NodePosX)
		{
			// A backward edge or loop already has its own layout. Use a free lane beside its source.
			Slot = FindSlot(FIntPoint(Left + Gap, Before->NodePosY), Size, Existing, false);
		}
		else
		{
			TSet<UEdGraphNode*> Boundary = StripSet;
			Boundary.Add(Before);
			const auto Tail = CollectTail(MakeArrayView(&After, 1), Boundary, bExec);
			TSet<UEdGraphNode*> Excluded = StripSet;
			Excluded.Append(Tail);
			auto Fixed = Boxes.Obstacles(Graph, Excluded);
			Slot = FindSlot(FIntPoint(Left + Gap, Before->NodePosY), Size, Fixed, false);
			Fixed.Add(FIntRect(Slot, Slot + Size));
			TArray<FIntRect> Moving;
			for (UEdGraphNode* Node : Tail) Moving.Add(Boxes.Rect(*Node));
			const int32 Need = FMath::Max(0, Slot.X + Size.X + Gap - After->NodePosX);
			ShiftTail(Tail, RightwardClearance(Moving, Fixed, Need));
		}
	}
	for (UEdGraphNode* Node : Strip)
	{
		Move(*Node, Slot);
		Slot.X += Boxes.Size(*Node).X + Gap;
	}
	return Strip;
}

TOptional<FRemoval> CaptureRemoval(UEdGraphNode& Node)
{
	if (!IsBox(&Node)) return {};
	const bool bExec = Node.Pins.ContainsByPredicate([](const UEdGraphPin* Pin) { return Pin && IsExec(*Pin); });
	const auto Inputs = NeighborPins(Node, EGPD_Input, bExec);
	const auto Outputs = NeighborPins(Node, EGPD_Output, bExec);
	if (Inputs.Num() != 1 || Outputs.IsEmpty()) return {};
	UEdGraphPin* From = Inputs[0];
	const UEdGraphNode* Before = From->GetOwningNode();
	if (Before == &Node || Before->GetGraph() != Node.GetGraph()) return {};
	FRemoval Removal;
	Removal.Source = FEdGraphPinReference(From);
	for (UEdGraphPin* To : Outputs)
	{
		const UEdGraphNode* After = To->GetOwningNode();
		if (After == &Node || After == Before || After->GetGraph() != Node.GetGraph()) return {};
		Removal.Destinations.Emplace(To);
	}
	FBoxes Boxes;
	Removal.RemovedBounds = Boxes.Rect(Node);
	return Removal;
}

void CompactRemoval(UEdGraph& Graph, const FRemoval& Removal)
{
	const UEdGraphPin* From = Removal.Source.Get();
	if (!From) return;
	UEdGraphNode* Before = From->GetOwningNode();
	FBoxes Boxes;
	const FIntRect BeforeBox = Boxes.Rect(*Before);
	const FIntRect Removed = Removal.RemovedBounds;
	if (BeforeBox.Min.X >= Removed.Min.X || !SameBand(BeforeBox, Removed)
		|| Removed.Min.X - BeforeBox.Max.X > MaxCompactGap) return;
	TArray<UEdGraphNode*> Starts;
	TSet<UEdGraphNode*> Boundary{Before};
	TOptional<int32> AvailableDistance;
	for (const FEdGraphPinReference& Reference : Removal.Destinations)
	{
		const UEdGraphPin* To = Reference.Get();
		if (!To) continue;
		UEdGraphNode* After = To->GetOwningNode();
		const FIntRect AfterBox = Boxes.Rect(*After);
		if (AfterBox.Min.X <= Removed.Min.X)
		{
			Boundary.Add(After);
			continue;
		}
		Starts.AddUnique(After);
		if (SameBand(Removed, AfterBox) && AfterBox.Min.X - Removed.Max.X <= MaxCompactGap)
		{
			const int32 Available = FMath::Clamp(AfterBox.Min.X - BeforeBox.Max.X - Gap, 0, Removed.Width() + Gap);
			AvailableDistance = AvailableDistance.IsSet() ? FMath::Min(*AvailableDistance, Available) : Available;
		}
	}
	int32 Distance = AvailableDistance.Get(0);
	if (Distance == 0) return;
	const auto Tail = CollectTail(Starts, Boundary, IsExec(*From));
	const auto Fixed = Boxes.Obstacles(Graph, Tail);
	for (UEdGraphNode* Node : Tail)
	{
		const FIntRect Moving = Boxes.Rect(*Node);
		for (const FIntRect& Box : Fixed)
		{
			if (Box.Min.X <= Moving.Min.X && SameBand(Box, Moving))
			{
				Distance = FMath::Min(Distance, FMath::Max(0, Moving.Min.X - Box.Max.X - MinimumGap));
			}
		}
	}
	ShiftTail(Tail, -Distance);
}

int32 ArrangeNewFunction(UEdGraph& Graph)
{
	UEdGraphNode* Entry = nullptr;
	for (UEdGraphNode* Node : Graph.Nodes)
	{
		if (Node && Node->IsA<UK2Node_FunctionEntry>()) { Entry = Node; break; }
	}
	if (!Entry) return 0;
	TMap<UEdGraphNode*, int32> Columns{{Entry, 0}};
	TArray<UEdGraphNode*> Queue{Entry};
	TArray<TArray<UEdGraphNode*>> Layers{{Entry}};
	for (int32 Index = 0; Index < Queue.Num(); ++Index)
	{
		const int32 NextLayer = Columns.FindChecked(Queue[Index]) + 1;
		for (UEdGraphNode* Node : NextNodes(*Queue[Index], true))
		{
			if (Columns.Contains(Node)) continue;
			Columns.Add(Node, NextLayer);
			Queue.Add(Node);
			if (Layers.Num() <= NextLayer) Layers.AddDefaulted();
			Layers[NextLayer].Add(Node);
		}
	}
	FBoxes Boxes;
	const FIntPoint Origin = Position(*Entry);
	int32 X = Origin.X;
	int32 Bottom = Origin.Y;
	int32 Moved = 0;
	for (const auto& Layer : Layers)
	{
		int32 Y = Origin.Y;
		int32 Width = 0;
		for (UEdGraphNode* Node : Layer)
		{
			Moved += Move(*Node, FIntPoint(X, Y));
			const FIntPoint Size = Boxes.Size(*Node);
			Y += Size.Y + Gap;
			Width = FMath::Max(Width, Size.X);
		}
		X += Width + Gap;
		Bottom = FMath::Max(Bottom, Y);
	}
	X = Origin.X;
	for (UEdGraphNode* Node : Graph.Nodes)
	{
		if (!IsBox(Node) || Columns.Contains(Node)) continue;
		Moved += Move(*Node, FIntPoint(X, Bottom));
		X += Boxes.Size(*Node).X + Gap;
	}
	return Moved;
}
}
