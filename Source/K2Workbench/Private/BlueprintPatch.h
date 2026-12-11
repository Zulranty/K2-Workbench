#pragma once

#include "CoreMinimal.h"
#include "EdGraph/EdGraphPin.h"
#include "MCPGraphPlacement.h"

class FJsonValue;
class UBlueprint;
class UBlueprintNodeSpawner;
class UEdGraph;
class UEdGraphNode;
class UEdGraphPin;
class UK2Node_CreateDelegate;
class UK2Node_Variable;

namespace RustUAsset
{
struct FNeighborSelector
{
	FString Node;
	FName Pin;
	EEdGraphPinDirection LocalDirection = EGPD_Input;
};

struct FOperation
{
	TArray<FString> Tokens;
	// A zero GUID marks the shorthand for a fragment with exactly one imported node.
	TMap<FString, FGuid> PasteAliases;
	TArray<FNeighborSelector, TInlineAllocator<2>> Neighbors;
	TMap<FString, FString> PinRemap;
};

struct FGraphPatch
{
	FName Name;
	FString Address;
	TArray<FOperation> Operations;
};

bool ParsePatch(const FString& Json, TArray<FGraphPatch>& Graphs, FString& Error);
UEdGraph* FindGraph(UBlueprint& Blueprint, const FString& Address, FString& Error);
FString ProjectAssetFilename(const UPackage* Package);
FString ReadPackageRevision(const FString& File);
bool IsSignatureOperation(const FString& Verb);
bool IsPatchMemberName(const FString& Text);
bool IsLocalDeclarationOperation(const FString& Verb);
bool ApplySignature(UBlueprint& Blueprint, UEdGraph& Graph, const FOperation& Operation,
	const TArray<UBlueprint*>& Candidates, TMap<UBlueprint*, TArray<UEdGraph*>>& CandidateGraphs,
	TSet<UBlueprint*>& Touched, TSet<const UEdGraph*>& TouchedGraphs, FString& Error);

class FGraphEditor
{
public:
	struct FEditedPins
	{
		TMap<FName, TSet<FGuid>> ByNode;
		bool bComplete = true;
	};

	explicit FGraphEditor(UEdGraph& InGraph);

	bool Apply(const FOperation& Operation, FString& Error, FEditedPins* EditedPins = nullptr, bool* Changed = nullptr,
		bool bTrackRemovedWire = true);
	bool PrepareInsertion(TConstArrayView<FOperation> Operations, FString& Error);
	bool FinalizePastedDelegates(FString& Error);
	void FinishPlacement();
	UEdGraphPin* Pin(const FString& Address, EEdGraphPinDirection Direction, FString& Error,
		const FString* Expected = nullptr) const;
	void InvalidateActions() { NodeActions.Reset(); }
	bool HasLocalEdits() const { return bEditedLocals; }
	const TSet<const UEdGraph*>& ChangedLocalGraphs() const { return LocalReferenceGraphs; }

private:
	UEdGraphNode* Node(const FString& Address) const;
	UEdGraphPin* PinByTitle(const FString& Selector, EEdGraphPinDirection Direction, const FString* Expected,
		FString& Error, TConstArrayView<FNeighborSelector> Neighbors = {}) const;
	bool IsAliasAvailable(const FString& Alias) const;
	bool Paste(const FOperation& Operation, FString& Error);
	bool AddNode(const FOperation& Operation, FString& Error);
	bool EditLocal(const FOperation& Operation, FString& Error);
	UK2Node_Variable* CreateLocalNode(const FOperation& Operation, int32 X, FString& Error);
	bool ReplaceNode(const FOperation& Operation, FString& Error);
	UEdGraph& Graph;
	TMap<FString, UEdGraphNode*> Aliases;
	mutable TOptional<TMap<FString, FString>> PinIds;
	TMap<FString, const UBlueprintNodeSpawner*> NodeActions;
	TSet<UEdGraphNode*> AwaitingPlacement;
	TMap<UK2Node_CreateDelegate*, FName> PastedDelegates;
	TArray<K2GraphPlacement::FWire> RemovedWires;
	TOptional<int32> NextX;
	bool bFreshFunction = false;
	bool bAddedNodes = false;
	bool bEditedLocals = false;
	TSet<const UEdGraph*> LocalReferenceGraphs;
};
}
