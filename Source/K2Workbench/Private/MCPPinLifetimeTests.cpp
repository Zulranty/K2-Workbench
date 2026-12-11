#if WITH_DEV_AUTOMATION_TESTS

#include "MCPCommandHandler.h"

#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/DataTable.h"
#include "GameFramework/Actor.h"
#include "K2Node_GetDataTableRow.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "UObject/Package.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2WorkbenchPinLifetimeTest, "K2Workbench.Blueprint.PinLifetime",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2WorkbenchPinLifetimeTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("BP_PinLifetime_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	UPackage* Package = CreatePackage(*(TEXT("/Game/") + Name));
	UBlueprint* Blueprint = FKismetEditorUtilities::CreateBlueprint(
		AActor::StaticClass(), Package, FName(*Name), BPTYPE_Normal,
		UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
	if (!TestNotNull(TEXT("Created Blueprint"), Blueprint)) return false;
	ON_SCOPE_EXIT { Package->SetDirtyFlag(false); };
	if (!TestFalse(TEXT("Blueprint has an event graph"), Blueprint->UbergraphPages.IsEmpty())) return false;

	UEdGraph* Graph = Blueprint->UbergraphPages[0];
	FGraphNodeCreator<UK2Node_GetDataTableRow> Creator(*Graph);
	auto* Node = Creator.CreateNode();
	Creator.Finalize();
	const auto Dispatch = [Blueprint, Graph](const TCHAR* Command, const TSharedRef<FJsonObject>& Params)
	{
		Params->SetStringField(TEXT("path"), Blueprint->GetPathName());
		Params->SetStringField(TEXT("graphName"), Graph->GetName());
		const auto Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("cmd"), Command);
		Request->SetObjectField(TEXT("params"), Params);
		return FMCPCommandHandler::Dispatch(Request);
	};

	const auto Variable = MakeShared<FJsonObject>();
	Variable->SetStringField(TEXT("variableName"), FString::ChrN(NAME_SIZE, TEXT('A')));
	Variable->SetStringField(TEXT("type"), TEXT("bool"));
	const auto NameResult = Dispatch(TEXT("add_variable"), Variable);
	FString Error;
	TestFalse(TEXT("Oversized variable name is rejected"), NameResult->GetBoolField(TEXT("ok")));
	NameResult->TryGetStringField(TEXT("error"), Error);
	TestTrue(TEXT("Variable name error identifies the length limit"), Error.StartsWith(TEXT("variable_name_too_long")));
	TestTrue(TEXT("Rejected variable was never added"), Blueprint->NewVariables.IsEmpty());
	Variable->SetStringField(TEXT("variableName"), TEXT("ValidVariable"));
	TestTrue(TEXT("A valid variable can still be added"), Dispatch(TEXT("add_variable"), Variable)->GetBoolField(TEXT("ok")));

	UScriptStruct* OriginalRowType = LoadObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.MLLevelSetModelInferenceInfo"));
	UScriptStruct* ReplacementRowType = LoadObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.MLLevelSetModelAndBonesBinningInfo"));
	if (!TestNotNull(TEXT("Original row type"), OriginalRowType) || !TestNotNull(TEXT("Replacement row type"), ReplacementRowType))
	{
		return false;
	}
	const auto MakeTable = [Package](FName TableName, UScriptStruct* RowType)
	{
		auto* Table = NewObject<UDataTable>(Package, TableName, RF_Public);
		Table->RowStruct = RowType;
		return Table;
	};
	const UDataTable* OriginalTable = MakeTable(TEXT("OriginalRows"), OriginalRowType);
	const UDataTable* SameTypeTable = MakeTable(TEXT("SameTypeRows"), OriginalRowType);
	const UDataTable* ReplacementTable = MakeTable(TEXT("ReplacementRows"), ReplacementRowType);
	const FString NodeId = Node->NodeGuid.ToString();
	const auto SetTable = [&](const UDataTable& Table)
	{
		const auto Args = MakeShared<FJsonObject>();
		Args->SetStringField(TEXT("nodeId"), NodeId);
		Args->SetStringField(TEXT("pinName"), Node->GetDataTablePin()->PinName.ToString());
		Args->SetStringField(TEXT("value"), Table.GetPathName());
		return Dispatch(TEXT("set_pin_default_value"), Args)->GetBoolField(TEXT("ok"));
	};
	if (!TestTrue(TEXT("Set original table through K2"), SetTable(*OriginalTable))) return false;
	if (!TestTrue(TEXT("Original table is assigned"), Node->GetDataTablePin()->DefaultObject == OriginalTable)) return false;

	const auto Default = MakeShared<FJsonObject>();
	Default->SetStringField(TEXT("node"), NodeId);
	Default->SetStringField(TEXT("pin"), Node->GetDataTablePin()->PinName.ToString());
	Default->SetStringField(TEXT("value"), SameTypeTable->GetPathName());
	const auto Invalid = MakeShared<FJsonObject>(*Default);
	Invalid->SetStringField(TEXT("pin"), TEXT("NonexistentPin"));
	const auto Batch = MakeShared<FJsonObject>();
	Batch->SetArrayField(TEXT("pinDefaults"), {MakeShared<FJsonValueObject>(Default), MakeShared<FJsonValueObject>(Invalid)});
	Batch->SetBoolField(TEXT("compile"), false);
	const auto Failure = Dispatch(TEXT("build_graph"), Batch);
	TestFalse(TEXT("The second default makes the batch fail"), Failure->GetBoolField(TEXT("ok")));
	Failure->TryGetStringField(TEXT("error"), Error);
	TestTrue(TEXT("The second default is the rejected step"), Error.StartsWith(TEXT("pinDefault 1")));
	TestTrue(TEXT("The first default's object was restored"), Node->GetDataTablePin()->DefaultObject == OriginalTable);

	const UEdGraphSchema_K2* Schema = GetDefault<UEdGraphSchema_K2>();
	UEdGraphPin* ResultPin = Node->GetResultPin();
	if (!TestTrue(TEXT("The original row type supports Split Struct Pin"), Schema->CanSplitStructPin(*ResultPin)))
	{
		return false;
	}
	Schema->SplitPin(ResultPin, false);
	if (!TestFalse(TEXT("The result has a real split pin"), ResultPin->SubPins.IsEmpty())) return false;
	const FEdGraphPinReference SplitPin(ResultPin->SubPins[0]);
	TestNotNull(TEXT("The split pin can be resolved before changing the row type"), SplitPin.Get());
	TestTrue(TEXT("Changing the row type succeeds"), SetTable(*ReplacementTable));
	TestNull(TEXT("The obsolete split pin can no longer be resolved"), SplitPin.Get());
	TestEqual(TEXT("The live output pin has the new row type"), Node->GetReturnTypeForStruct(), ReplacementRowType);
	return true;
}

#endif
