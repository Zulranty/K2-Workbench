#if WITH_DEV_AUTOMATION_TESTS

#include "BlueprintPatch.h"
#include "Dom/JsonValue.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "K2Node_Knot.h"
#include "MCPCommandHandler.h"
#include "Misc/AutomationTest.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2WorkbenchNodeAddressTest, "K2Workbench.Blueprint.NodeAddresses",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2WorkbenchNodeAddressTest::RunTest(const FString& Parameters)
{
	const FString PackageName = TEXT("/Game/K2WorkbenchNodeAddressTest_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	UPackage* Package = CreatePackage(*PackageName);
	UBlueprint* Blueprint = NewObject<UBlueprint>(Package, *FPackageName::GetLongPackageAssetName(PackageName));
	UEdGraph* Graph = NewObject<UEdGraph>(Blueprint, TEXT("EventGraph"));
	Graph->Schema = UEdGraphSchema_K2::StaticClass();
	Blueprint->UbergraphPages.Add(Graph);

	const auto AddReroute = [Graph](const TCHAR* Name, const FGuid& Guid)
	{
		UK2Node_Knot* Node = NewObject<UK2Node_Knot>(Graph, Name);
		Node->AllocateDefaultPins();
		Node->NodeGuid = Guid;
		Graph->Nodes.Add(Node);
		return Node;
	};
	const FGuid DuplicateGuid(0x1234ABCD, 0x10000000, 0, 0);
	const UK2Node_Knot* Missing = AddReroute(TEXT("KnotWithoutGuid"), FGuid());
	const UK2Node_Knot* DuplicateA = AddReroute(TEXT("DuplicateKnotA"), DuplicateGuid);
	const UK2Node_Knot* DuplicateB = AddReroute(TEXT("DuplicateKnotB"), DuplicateGuid);
	const UK2Node_Knot* Unique = AddReroute(TEXT("UniqueKnot"), FGuid(0x1234ABCD, 0x20000000, 0, 0));

	const auto Dispatch = [Blueprint](const TCHAR* Command, const TCHAR* Key, const FString& Value)
	{
		const auto Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("path"), Blueprint->GetPathName());
		Params->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Params->SetStringField(Key, Value);
		const auto Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("cmd"), Command);
		Request->SetObjectField(TEXT("params"), Params);
		return FMCPCommandHandler::Dispatch(Request);
	};

	const auto Summary = Dispatch(TEXT("k2_read_blueprint"), TEXT("source"), TEXT("live"));
	const TSharedPtr<FJsonObject>* SummaryResult = nullptr;
	if (!TestTrue(TEXT("Workbench reads the graph"), Summary->TryGetObjectField(TEXT("result"), SummaryResult)))
	{
		return false;
	}
	TMap<FString, FString> Addresses;
	for (const auto& Node : (*SummaryResult)->GetArrayField(TEXT("nodes")))
	{
		const auto& Record = Node->AsObject();
		Addresses.Add(Record->GetStringField(TEXT("name")), Record->GetStringField(TEXT("id")));
	}
	TestEqual(TEXT("Missing GUID falls back to object name"), Addresses.FindRef(Missing->GetName()), Missing->GetName());
	TestEqual(TEXT("First duplicate falls back to object name"), Addresses.FindRef(DuplicateA->GetName()), DuplicateA->GetName());
	TestEqual(TEXT("Second duplicate falls back to object name"), Addresses.FindRef(DuplicateB->GetName()), DuplicateB->GetName());
	TestEqual(TEXT("Unique GUID keeps its short ID"), Addresses.FindRef(Unique->GetName()), FString(TEXT("1234ABCD")));

	const RustUAsset::FGraphEditor GraphEditor(*Graph);
	for (const UK2Node_Knot* Expected : {Missing, DuplicateA, DuplicateB, Unique})
	{
		const FString Address = Addresses.FindRef(Expected->GetName());
		const auto Detail = Dispatch(TEXT("read_blueprint_node_detail"), TEXT("nodeId"), Address);
		const TSharedPtr<FJsonObject>* NodeResult = nullptr;
		if (TestTrue(TEXT("Node detail accepts the emitted address"), Detail->TryGetObjectField(TEXT("result"), NodeResult)))
		{
			const FString DetailId = Expected == Unique ? Unique->NodeGuid.ToString(EGuidFormats::Digits) : Expected->GetName();
			TestEqual(TEXT("Detail identifies the selected node"), (*NodeResult)->GetStringField(TEXT("id")), DetailId);
		}
		FString PatchError;
		TestTrue(TEXT("Patch resolves the input pin on the same node"),
			GraphEditor.Pin(Address + TEXT(".InputPin"), EGPD_Input, PatchError) == Expected->GetInputPin());
	}

	const auto Ambiguous = Dispatch(TEXT("read_blueprint_node_detail"), TEXT("nodeId"), DuplicateGuid.ToString(EGuidFormats::Digits));
	TestTrue(TEXT("An ambiguous full GUID is refused"),
		Ambiguous->GetStringField(TEXT("error")).StartsWith(TEXT("ambiguous_node_id:")));
	const auto Legacy = Dispatch(TEXT("read_blueprint_node_detail"), TEXT("nodeId"), TEXT("n3"));
	TestTrue(TEXT("A numeric legacy index remains valid"), Legacy->GetBoolField(TEXT("ok")));
	const auto Malformed = Dispatch(TEXT("read_blueprint_node_detail"), TEXT("nodeId"), TEXT("not-an-index"));
	TestFalse(TEXT("An unknown name is not treated as index zero"), Malformed->GetBoolField(TEXT("ok")));
	return true;
}

#endif
