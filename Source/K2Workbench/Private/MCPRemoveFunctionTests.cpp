#if WITH_DEV_AUTOMATION_TESTS

#include "MCPCommandHandler.h"

#include "BlueprintEditor.h"
#include "Editor.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "GameFramework/Actor.h"
#include "GraphEditor.h"
#include "IDetailsView.h"
#include "K2Node_FunctionEntry.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/Package.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2WorkbenchRemoveOpenFunctionTest, "K2Workbench.Blueprint.RemoveOpenFunction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2WorkbenchRemoveOpenFunctionTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("BP_RemoveOpenFunction_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	UPackage* Package = CreatePackage(*(TEXT("/Game/") + Name));
	UBlueprint* Blueprint = FKismetEditorUtilities::CreateBlueprint(
		AActor::StaticClass(), Package, FName(*Name), BPTYPE_Normal,
		UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
	if (!TestNotNull(TEXT("Created a disposable Blueprint"), Blueprint)) return false;

	const auto AddFunction = [Blueprint](FName FunctionName)
	{
		UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(
			Blueprint, FunctionName, UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
		FBlueprintEditorUtils::AddFunctionGraph(Blueprint, Graph, true, static_cast<UClass*>(nullptr));
		return Graph;
	};
	UEdGraph* Target = AddFunction(TEXT("FunctionToRemove"));
	UEdGraph* Keep = AddFunction(TEXT("FunctionToKeep"));
	TArray<UK2Node_FunctionEntry*> Entries;
	Target->GetNodesOfClass(Entries);
	if (!TestEqual(TEXT("One selected function entry is available"), Entries.Num(), 1)) return false;

	auto* Subsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!TestTrue(TEXT("Opened the Blueprint editor"), Subsystem->OpenEditorForAsset(Blueprint))) return false;
	ON_SCOPE_EXIT
	{
		Package->SetDirtyFlag(false);
		Subsystem->CloseAllEditorsForAsset(Blueprint);
	};
	const auto Editor = StaticCastSharedPtr<FBlueprintEditor>(FKismetEditorUtilities::GetIBlueprintEditorForObject(Blueprint, false));
	if (!TestTrue(TEXT("Resolved the Blueprint editor"), Editor.IsValid())) return false;
	if (!TestTrue(TEXT("Opened the unrelated function tab"), Editor->OpenGraphAndBringToFront(Keep).IsValid())) return false;
	const auto GraphEditor = Editor->OpenGraphAndBringToFront(Target);
	if (!TestTrue(TEXT("Opened the function tab to remove"), GraphEditor.IsValid())) return false;
	GraphEditor->SetNodeSelection(Entries[0], true);
	const auto Inspector = Editor->GetInspector();
	const auto Details = Inspector->GetPropertyView();
	const TArray<UObject*> Selected{Entries[0]};
	Inspector->ShowDetailsForObjects(Selected);
	Details->SetObjects(Selected, true);
	const auto HasEntryDetails = [&]()
	{
		return Details->GetSelectedObjects().ContainsByPredicate(
			[Entry = Entries[0]](const TWeakObjectPtr<UObject>& Object) { return Object.Get() == Entry; });
	};
	const auto HasOpenTab = [&Editor](const UEdGraph* Graph)
	{
		TArray<TSharedPtr<SDockTab>> Tabs;
		return Editor->FindOpenTabsContainingDocument(Graph, Tabs);
	};
	if (!TestTrue(TEXT("Details displays the selected entry"), HasEntryDetails())) return false;

	const auto Request = MakeShared<FJsonObject>();
	const auto Params = MakeShared<FJsonObject>();
	Params->SetStringField(TEXT("path"), Blueprint->GetPathName());
	Params->SetStringField(TEXT("functionName"), Target->GetName());
	Request->SetStringField(TEXT("cmd"), TEXT("remove_function"));
	Request->SetObjectField(TEXT("params"), Params);
	const auto Result = FMCPCommandHandler::Dispatch(Request);
	FString Error;
	Result->TryGetStringField(TEXT("error"), Error);
	if (!TestTrue(*FString::Printf(TEXT("K2 removed the function (%s)"), *Error),
		Result->GetBoolField(TEXT("ok"))))
	{
		return false;
	}

	TestFalse(TEXT("The removed graph is detached from the Blueprint"), Blueprint->FunctionGraphs.Contains(Target));
	TestFalse(TEXT("The removed document is closed"), HasOpenTab(Target));
	TestFalse(TEXT("The old entry is absent from Details before the next tick"), HasEntryDetails());
	TestTrue(TEXT("The unrelated function tab stays open"), HasOpenTab(Keep));
	if (!HasEntryDetails())
	{
		Inspector->Tick(Inspector->GetCachedGeometry(), FPlatformTime::Seconds(), 0.0f);
		TestFalse(TEXT("Deferred Details refresh cannot select the old entry again"), HasEntryDetails());
		Details->ForceRefresh();
	}
	if (TestTrue(TEXT("Removal remains one undoable edit"), GEditor->UndoTransaction(false)))
	{
		TestTrue(TEXT("Undo restores the function graph"), Blueprint->FunctionGraphs.Contains(Target));
	}
	return true;
}

#endif
