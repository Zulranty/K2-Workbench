#if WITH_DEV_AUTOMATION_TESTS

#include "MCPCommandHandler.h"

#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphSchema.h"
#include "Misc/AutomationTest.h"
#include "WidgetBlueprint.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2WorkbenchWidgetGuidTest, "K2Workbench.Widget.GuidSafety",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2WorkbenchWidgetGuidTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("WBP_WidgetGuid_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Package = TEXT("/Game/") + Name;
	const FString Path = Package + TEXT(".") + Name;
	const auto Dispatch = [&Path](const TCHAR* Command, const TSharedRef<FJsonObject>& Params)
	{
		Params->SetStringField(TEXT("path"), Path);
		const auto Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("cmd"), Command);
		Request->SetObjectField(TEXT("params"), Params);
		return FMCPCommandHandler::Dispatch(Request);
	};
	const auto Create = MakeShared<FJsonObject>();
	Create->SetStringField(TEXT("packagePath"), Package);
	Create->SetBoolField(TEXT("save"), false);
	if (!TestTrue(TEXT("Create test Widget Blueprint"), Dispatch(TEXT("create_widget_blueprint"), Create)->GetBoolField(TEXT("ok"))))
		return false;
	auto* Blueprint = FindObject<UWidgetBlueprint>(nullptr, *Path);
	if (!TestNotNull(TEXT("Find test Widget Blueprint"), Blueprint)) return false;

	const auto Add = MakeShared<FJsonObject>();
	Add->SetStringField(TEXT("widgetClass"), TEXT("Button"));
	Add->SetStringField(TEXT("name"), TEXT("TargetButton"));
	if (!TestTrue(TEXT("Add test widget"), Dispatch(TEXT("add_widget"), Add)->GetBoolField(TEXT("ok")))) return false;
	const FName Button(TEXT("TargetButton")), Obsolete(TEXT("DeletedWidget"));
	auto& Guids = Blueprint->WidgetVariableNameToGuidMap;
	const auto Clean = Guids;
	if (!TestTrue(TEXT("Expect a root and a button GUID"), Clean.Num() == 2 && Clean.Contains(Button))) return false;
	Guids.Remove(Button);
	Guids.Add(Obsolete, FGuid::NewGuid());

	const auto Compile = Dispatch(TEXT("compile_blueprint"), MakeShared<FJsonObject>());
	if (!TestTrue(TEXT("Compile repairs the GUID table before UMG runs"), Compile->GetBoolField(TEXT("ok")))) return false;
	TestTrue(TEXT("Missing GUID restored"), Guids.FindRef(Button).IsValid());
	TestFalse(TEXT("Deleted widget GUID removed"), Guids.Contains(Obsolete));
	for (const auto& Entry : Clean)
	{
		if (Entry.Key != Button) TestEqual(TEXT("Existing GUID preserved"), Guids.FindRef(Entry.Key), Entry.Value);
	}

	const auto BeforePreview = Guids;
	const auto Rename = MakeShared<FJsonObject>();
	Rename->SetStringField(TEXT("op"), TEXT("rename"));
	Rename->SetStringField(TEXT("widget"), Button.ToString());
	Rename->SetStringField(TEXT("name"), TEXT("PreviewButton"));
	const auto Patch = MakeShared<FJsonObject>();
	Patch->SetArrayField(TEXT("steps"), { MakeShared<FJsonValueObject>(Rename) });
	const auto Preview = Dispatch(TEXT("k2_widget_patch"), Patch);
	TestTrue(TEXT("Preview rename"), Preview->GetBoolField(TEXT("ok")));
	TestTrue(TEXT("Preview restores the exact GUID table"), Guids.OrderIndependentCompareEqual(BeforePreview));

	const auto Recursive = MakeShared<FJsonObject>();
	Recursive->SetStringField(TEXT("widgetClass"), Blueprint->GeneratedClass->GetPathName());
	Recursive->SetStringField(TEXT("name"), TEXT("RecursiveWidget"));
	const auto Recursion = Dispatch(TEXT("add_widget"), Recursive);
	TestFalse(TEXT("Recursive widget construction declined"), Recursion->GetBoolField(TEXT("ok")));
	TestTrue(TEXT("Recursive insertion reports its cause"), Recursion->GetStringField(TEXT("error")).Contains(TEXT("widget_class_cycle")));

	for (const auto& Entry : BeforePreview)
	{
		if (Entry.Key != Button) Guids.Add(Button, Entry.Value);
	}
	const auto Conflicting = Guids;
	const auto Refused = Dispatch(TEXT("compile_blueprint"), MakeShared<FJsonObject>());
	TestFalse(TEXT("Ambiguous existing GUIDs are refused"), Refused->GetBoolField(TEXT("ok")));
	TestTrue(TEXT("Conflict does not rewrite either GUID"), Guids.OrderIndependentCompareEqual(Conflicting));
	Guids = BeforePreview;

	auto* ForeignGraph = NewObject<UEdGraph>(Blueprint, TEXT("ForeignSchema"));
	ForeignGraph->Schema = UEdGraphSchema::StaticClass();
	Blueprint->UbergraphPages.Add(ForeignGraph);
	const auto AddNode = MakeShared<FJsonObject>();
	AddNode->SetStringField(TEXT("graphName"), ForeignGraph->GetName());
	AddNode->SetStringField(TEXT("nodeType"), TEXT("Branch"));
	const auto SchemaFailure = Dispatch(TEXT("add_node"), AddNode);
	TestFalse(TEXT("Non-K2 graph refuses a K2 node"), SchemaFailure->GetBoolField(TEXT("ok")));
	TestTrue(TEXT("Schema mismatch reports its cause"), SchemaFailure->GetStringField(TEXT("error")).Contains(TEXT("unsupported_graph_schema")));
	TestTrue(TEXT("Invalid schema leaves the graph untouched"), ForeignGraph->Nodes.IsEmpty());
	Blueprint->UbergraphPages.Remove(ForeignGraph);
	return true;
}

#endif
