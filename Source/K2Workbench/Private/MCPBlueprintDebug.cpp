#include "MCPCommandHandler.h"

#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "K2Node_FunctionEntry.h"
#include "Kismet2/Breakpoint.h"
#include "Kismet2/KismetDebugUtilities.h"
#include "MCPNodeAddress.h"
#include "MCPResponse.h"
#include "UObject/Script.h"
#include "UObject/Stack.h"
#include "UObject/UnrealType.h"

namespace
{
	TSharedRef<FJsonObject> DescribeDebugNode(const UEdGraphNode& Node)
	{
		const auto Result = MakeShared<FJsonObject>();
		Result->SetStringField(TEXT("node"), Node.NodeGuid.ToString(EGuidFormats::Digits));
		Result->SetStringField(TEXT("title"), Node.GetNodeTitle(ENodeTitleType::ListView).ToString());
		if (const auto* Graph = Node.GetGraph())
		{
			Result->SetStringField(TEXT("graph"), Graph->GetName());
			Result->SetStringField(TEXT("path"), Graph->GetOutermost()->GetName());
		}
		return Result;
	}

	const TCHAR* PinValueStatus(FKismetDebugUtilities::EWatchTextResult Status)
	{
		switch (Status)
		{
		case FKismetDebugUtilities::EWTR_Valid: return TEXT("valid");
		case FKismetDebugUtilities::EWTR_NotInScope: return TEXT("not_in_scope");
		case FKismetDebugUtilities::EWTR_NoDebugObject: return TEXT("no_debug_object");
		case FKismetDebugUtilities::EWTR_NoProperty: return TEXT("no_debug_property");
		default: return TEXT("unavailable");
		}
	}

#if DO_BLUEPRINT_GUARD
	UBlueprint* GetFrameBlueprint(const FFrame& Frame)
	{
		const UClass* Class = Cast<UClass>(Frame.Node->GetOuter());
		return Class ? Cast<UBlueprint>(Class->ClassGeneratedBy) : nullptr;
	}

	const UEdGraphNode* GetFrameInstruction(const FFrame& Frame)
	{
		const UPTRINT Code = reinterpret_cast<UPTRINT>(Frame.Code);
		const UPTRINT Script = reinterpret_cast<UPTRINT>(Frame.Node->Script.GetData());
		if (Code <= Script || Code - Script > static_cast<UPTRINT>(Frame.Node->Script.Num()))
		{
			return nullptr;
		}
		return FKismetDebugUtilities::FindSourceNodeForCodeLocation(
			Frame.Object, Frame.Node, static_cast<int32>(Code - Script - 1), true);
	}

	const void* GetFramePropertyValue(const FFrame& Frame, const FProperty& Property)
	{
		if (Property.HasAnyPropertyFlags(CPF_OutParm))
		{
			for (const FOutParmRec* Out = Frame.OutParms; Out; Out = Out->NextOutParm)
			{
				if (Out->Property == &Property && Out->PropAddr)
				{
					return Out->PropAddr;
				}
			}
		}
		return Frame.Locals ? Property.ContainerPtrToValuePtr<void>(Frame.Locals) : nullptr;
	}

	FString ExportBreakpointProperty(const FProperty& Property, const void* Address, UObject* Object)
	{
		FString Value;
		if (Property.ArrayDim == 1)
		{
			Property.ExportText_Direct(Value, Address, Address, Object, PPF_PropertyWindow | PPF_BlueprintDebugView);
			return Value;
		}
		Value = TEXT("(");
		for (int32 Index = 0; Index < Property.ArrayDim; ++Index)
		{
			if (Index > 0) Value += TEXT(",");
			const uint8* Element = static_cast<const uint8*>(Address) + Index * Property.GetElementSize();
			Property.ExportText_Direct(Value, Element, Element, Object, PPF_PropertyWindow | PPF_BlueprintDebugView);
		}
		Value += TEXT(")");
		return Value;
	}

	void SetBreakpointValue(FJsonObject& Entry, FString&& Value)
	{
		constexpr int32 MaxValueLength = 4096;
		if (Value.Len() > MaxValueLength)
		{
			Entry.SetNumberField(TEXT("valueLength"), Value.Len());
			Value.LeftInline(MaxValueLength);
		}
		Entry.SetStringField(TEXT("value"), MoveTemp(Value));
	}

	FKismetDebugUtilities::EWatchTextResult ReadFrameOutput(
		const FFrame& Frame, UBlueprint& Blueprint, const UEdGraphPin& Pin, FString& Value)
	{
		const FProperty* Property = FKismetDebugUtilities::FindClassPropertyForPin(&Blueprint, &Pin);
		if (!Property)
		{
			return FKismetDebugUtilities::EWTR_NoProperty;
		}
		const UFunction* Function = Property->GetOwner<UFunction>();
		if (!Function)
		{
			return FKismetDebugUtilities::GetWatchText(Value, &Blueprint, Frame.Object, &Pin);
		}
		// The generic watch resolver chooses the newest frame for the function. Read the selected
		// frame directly so recursive calls report the right locals and output slots.
		const void* Address = Function == Frame.Node ? GetFramePropertyValue(Frame, *Property) : nullptr;
		if (Function != Frame.Node)
		{
			const auto* OwnerClass = Cast<UBlueprintGeneratedClass>(Function->GetOuter());
			if (OwnerClass && Frame.Object->IsA(OwnerClass))
			{
				const uint8* PersistentFrame = OwnerClass->GetPersistentUberGraphFrame(Frame.Object, const_cast<UFunction*>(Function));
				if (PersistentFrame) Address = Property->ContainerPtrToValuePtr<void>(PersistentFrame);
			}
		}
		if (!Address)
		{
			return FKismetDebugUtilities::EWTR_NotInScope;
		}
		Value = ExportBreakpointProperty(*Property, Address, Frame.Object);
		return FKismetDebugUtilities::EWTR_Valid;
	}
#endif
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleBlueprintDebugValues(
	const TSharedPtr<FJsonObject>& Params, const UEdGraphNode* Instruction)
{
#if DO_BLUEPRINT_GUARD
	const FBlueprintContextTracker* Tracker = FBlueprintContextTracker::TryGet();
	if (!Instruction || !Tracker)
	{
		return MCPResponse::Error(TEXT("no_paused_blueprint_frame"));
	}
	const auto ScriptStack = Tracker->GetCurrentScriptStack();
	TArray<const FFrame*> Frames;
	for (int32 Index = ScriptStack.Num() - 1; Index >= 0; --Index)
	{
		const FFrame* Frame = ScriptStack[Index];
		if (Frame && Frame->Node && !Frame->Node->Script.IsEmpty() && IsValid(Frame->Object))
		{
			Frames.Add(Frame);
		}
	}
	double FrameIndex = 0;
	Params->TryGetNumberField(TEXT("frame"), FrameIndex);
	if (FrameIndex < 0 || FrameIndex >= Frames.Num() || FMath::FloorToDouble(FrameIndex) != FrameIndex)
	{
		return MCPResponse::Error(TEXT("debug_frame_out_of_range"));
	}
	const FFrame& Frame = *Frames[static_cast<int32>(FrameIndex)];
	UBlueprint* Blueprint = GetFrameBlueprint(Frame);
	const auto* FrameClass = Cast<UBlueprintGeneratedClass>(Frame.Node->GetOuter());
	const bool bUbergraph = FrameClass && FrameClass->UberGraphFunction == Frame.Node;
	FString Path, Scope = TEXT("all"), Match, GraphName, NodeId, Error;
	Params->TryGetStringField(TEXT("path"), Path);
	Params->TryGetStringField(TEXT("scope"), Scope);
	Params->TryGetStringField(TEXT("match"), Match);
	Params->TryGetStringField(TEXT("graph"), GraphName);
	Params->TryGetStringField(TEXT("node"), NodeId);
	if (!Path.IsEmpty() && (!Blueprint || (Path != Blueprint->GetPathName() && Path != Blueprint->GetOutermost()->GetName())))
	{
		return MCPResponse::Error(TEXT("debug_frame_blueprint_mismatch: ") + GetPathNameSafe(Blueprint));
	}
	if (Scope != TEXT("all") && Scope != TEXT("variables") && Scope != TEXT("outputs"))
	{
		return MCPResponse::Error(TEXT("invalid_debug_value_scope"));
	}
	const UEdGraphNode* FrameInstruction = FrameIndex == 0 ? Instruction : GetFrameInstruction(Frame);
	const UEdGraph* ActiveGraph = FrameInstruction ? FrameInstruction->GetGraph() : nullptr;
	const UEdGraph* FunctionGraph = Blueprint && !bUbergraph ? FindGraphByName(Blueprint, Frame.Node->GetName(), Error) : nullptr;
	const UEdGraph* OutputGraph = ActiveGraph ? ActiveGraph : FunctionGraph;
	if (!GraphName.IsEmpty())
	{
		OutputGraph = Blueprint ? FindGraphByName(Blueprint, GraphName, Error) : nullptr;
		if (!OutputGraph) return MCPResponse::Error(TEXT("debug_graph_not_found: ") + GraphName);
	}
	const UEdGraphNode* OutputNode = nullptr;
	if (!NodeId.IsEmpty())
	{
		OutputNode = OutputGraph ? MCPNodeAddress::Resolve(*OutputGraph, NodeId, MCPNodeAddress::EAddressMode::Patch, &Error) : nullptr;
		if (!OutputNode) return MCPResponse::Error(TEXT("debug_node_not_found: ") + Error);
	}

	double OffsetInput = 0, LimitInput = 64;
	Params->TryGetNumberField(TEXT("offset"), OffsetInput);
	Params->TryGetNumberField(TEXT("limit"), LimitInput);
	const int32 Offset = static_cast<int32>(FMath::Clamp(OffsetInput, 0.0, static_cast<double>(MAX_int32)));
	const int32 Limit = static_cast<int32>(FMath::Clamp(LimitInput, 1.0, 128.0));
	int32 Total = 0;
	TArray<TSharedPtr<FJsonValue>> Values;
	const auto Take = [&](const FString& Name)
	{
		if (!Match.IsEmpty() && !Name.Contains(Match, ESearchCase::IgnoreCase)) return false;
		const int32 Index = Total++;
		return Index >= Offset && Values.Num() < Limit;
	};
	const auto AddProperty = [&](const TCHAR* Kind, const FProperty& Property, const void* Address)
	{
		const auto Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("kind"), Kind);
		Entry->SetStringField(TEXT("name"), Property.GetName());
		Entry->SetStringField(TEXT("type"), Property.GetCPPType());
		Entry->SetStringField(TEXT("status"), Address ? TEXT("valid") : TEXT("not_in_scope"));
		if (Address) SetBreakpointValue(*Entry, ExportBreakpointProperty(Property, Address, Frame.Object));
		Values.Add(MakeShared<FJsonValueObject>(Entry));
	};
	if (Scope != TEXT("outputs"))
	{
		if (!bUbergraph)
		{
			for (TFieldIterator<FProperty> It(Frame.Node, EFieldIterationFlags::None); It; ++It)
			{
				if (It->HasAnyPropertyFlags(CPF_Parm) && Take(It->GetName()))
				{
					const TCHAR* Kind = It->HasAnyPropertyFlags(CPF_ReturnParm) ? TEXT("return")
						: It->HasAnyPropertyFlags(CPF_OutParm) && !It->HasAnyPropertyFlags(CPF_ReferenceParm) ? TEXT("out") : TEXT("argument");
					AddProperty(Kind, **It, GetFramePropertyValue(Frame, **It));
				}
			}
		}
		if (FunctionGraph)
		{
			for (const UEdGraphNode* Node : FunctionGraph->Nodes)
			{
				const auto* EntryNode = Cast<UK2Node_FunctionEntry>(Node);
				if (!EntryNode) continue;
				for (const FBPVariableDescription& Local : EntryNode->LocalVariables)
				{
					const auto* Property = FindFProperty<FProperty>(Frame.Node, Local.VarName);
					if (Property && Take(Property->GetName())) AddProperty(TEXT("local"), *Property, GetFramePropertyValue(Frame, *Property));
				}
				break;
			}
		}
		if (!Frame.Object->IsTemplate())
		{
			for (TFieldIterator<FProperty> It(Frame.Object->GetClass()); It; ++It)
			{
				if (It->HasAnyPropertyFlags(CPF_BlueprintVisible) && Take(It->GetName()))
				{
					AddProperty(TEXT("member"), **It, It->ContainerPtrToValuePtr<void>(Frame.Object));
				}
			}
		}
	}
	if (Scope != TEXT("variables") && Blueprint && OutputGraph)
	{
		for (const UEdGraphNode* Node : OutputGraph->Nodes)
		{
			if (!Node || (OutputNode && Node != OutputNode)) continue;
			for (const UEdGraphPin* Pin : Node->Pins)
			{
				if (!Pin || Pin->IsPendingKill() || Pin->bOrphanedPin || Pin->Direction != EGPD_Output
					|| Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec || !Take(Pin->PinName.ToString())) continue;
				const auto Entry = DescribeDebugNode(*Node);
				Entry->SetStringField(TEXT("kind"), TEXT("output"));
				Entry->SetStringField(TEXT("name"), Pin->PinName.ToString());
				Entry->SetStringField(TEXT("pinId"), Pin->PinId.ToString(EGuidFormats::Digits));
				FString Value;
				const auto Status = ReadFrameOutput(Frame, *Blueprint, *Pin, Value);
				Entry->SetStringField(TEXT("status"), PinValueStatus(Status));
				if (Status == FKismetDebugUtilities::EWTR_Valid) SetBreakpointValue(*Entry, MoveTemp(Value));
				Values.Add(MakeShared<FJsonValueObject>(Entry));
			}
		}
	}
	TArray<TSharedPtr<FJsonValue>> FramesJson;
	for (int32 Index = 0; Index < FMath::Min(Frames.Num(), 32); ++Index)
	{
		const FFrame& StackFrame = *Frames[Index];
		const auto Info = MakeShared<FJsonObject>();
		Info->SetNumberField(TEXT("frame"), Index);
		Info->SetStringField(TEXT("function"), StackFrame.Node->GetName());
		Info->SetStringField(TEXT("instance"), StackFrame.Object->GetPathName());
		if (const UBlueprint* Asset = GetFrameBlueprint(StackFrame)) Info->SetStringField(TEXT("path"), Asset->GetOutermost()->GetName());
		FramesJson.Add(MakeShared<FJsonValueObject>(Info));
	}
	const auto Result = MakeShared<FJsonObject>();
	Result->SetBoolField(TEXT("paused"), true);
	Result->SetNumberField(TEXT("frame"), FrameIndex);
	Result->SetNumberField(TEXT("frameCount"), Frames.Num());
	Result->SetArrayField(TEXT("frames"), MoveTemp(FramesJson));
	Result->SetStringField(TEXT("instance"), Frame.Object->GetPathName());
	if (OutputGraph) Result->SetStringField(TEXT("graph"), OutputGraph->GetName());
	Result->SetNumberField(TEXT("total"), Total);
	if (Offset < Total - Values.Num()) Result->SetNumberField(TEXT("nextOffset"), Offset + Values.Num());
	Result->SetArrayField(TEXT("values"), MoveTemp(Values));
	return MCPResponse::Ok(Result);
#else
	return MCPResponse::Error(TEXT("blueprint_frame_inspection_unavailable"));
#endif
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleBlueprintDebug(const TSharedPtr<FJsonObject>& Params)
{
	FString Action;
	if (!Params || !Params->TryGetStringField(TEXT("action"), Action))
		return MCPResponse::Error(TEXT("invalid_debug_action"));
	auto* Slate = FSlateApplication::IsInitialized() ? &FSlateApplication::Get() : nullptr;
	auto* Instruction = FKismetDebugUtilities::GetCurrentInstruction();
	const bool bPaused = Slate && Slate->InKismetDebuggingMode();
	const auto Result = MakeShared<FJsonObject>();
	Result->SetBoolField(TEXT("paused"), bPaused);
	if (Action == TEXT("values"))
	{
		return bPaused ? HandleBlueprintDebugValues(Params, Instruction) : MCPResponse::Error(TEXT("blueprint_debug_not_paused"));
	}
	if (Action == TEXT("read-pin") && !bPaused)
	{
		return MCPResponse::Error(TEXT("blueprint_debug_not_paused"));
	}

	if (Action == TEXT("continue") || Action == TEXT("step-into") || Action == TEXT("step-over") || Action == TEXT("step-out"))
	{
		if (!bPaused) return MCPResponse::Error(TEXT("blueprint_debug_not_paused"));
		if (Action == TEXT("step-into")) FKismetDebugUtilities::RequestSingleStepIn();
		if (Action == TEXT("step-over")) FKismetDebugUtilities::RequestStepOver();
		if (Action == TEXT("step-out")) FKismetDebugUtilities::RequestStepOut();
		Slate->LeaveDebuggingMode(Action != TEXT("continue"));
		Result->SetBoolField(TEXT("requested"), true);
		return MCPResponse::Ok(Result);
	}

	FString Path, Error;
	Params->TryGetStringField(TEXT("path"), Path);
	UBlueprint* Blueprint = nullptr;
	if (!Path.IsEmpty())
	{
		// During an in-frame stop, load nothing and do not compile or mutate assets.
		if (!Path.Contains(TEXT("."))) Path += TEXT(".") + FPackageName::GetShortName(Path);
		Blueprint = bPaused ? FindObject<UBlueprint>(nullptr, *Path) : LoadBlueprintByPath(Path, Error);
		if (!Blueprint) return MCPResponse::Error(TEXT("blueprint_not_available: ") + Path);
	}
	if (Action == TEXT("status"))
	{
		if (Instruction)
		{
			Result->SetObjectField(TEXT("instruction"), DescribeDebugNode(*Instruction));
			Result->SetStringField(TEXT("stack"), FFrame::GetScriptCallstack());
		}
		if (Blueprint)
		{
			Result->SetStringField(TEXT("instance"), GetPathNameSafe(Blueprint->GetObjectBeingDebugged()));
			TArray<TSharedPtr<FJsonValue>> Watches;
			FKismetDebugUtilities::ForeachPinWatch(Blueprint, [&](UEdGraphPin* Pin)
			{
				if (!Pin || !Pin->GetOwningNode()) return;
				const auto Watched = DescribeDebugNode(*Pin->GetOwningNode());
				Watched->SetStringField(TEXT("pin"), Pin->PinName.ToString());
				Watched->SetStringField(TEXT("pinId"), Pin->PinId.ToString(EGuidFormats::Digits));
				if (bPaused && Blueprint->GetObjectBeingDebugged())
				{
					FString Value;
					const auto Status = FKismetDebugUtilities::GetWatchText(Value, Blueprint, Blueprint->GetObjectBeingDebugged(), Pin);
					if (Status == FKismetDebugUtilities::EWTR_Valid) Watched->SetStringField(TEXT("value"), Value);
					else Watched->SetNumberField(TEXT("status"), static_cast<int32>(Status));
				}
				Watches.Add(MakeShared<FJsonValueObject>(Watched));
			});
			Result->SetArrayField(TEXT("watches"), MoveTemp(Watches));
		}
		return MCPResponse::Ok(Result);
	}
	if (!Blueprint) return MCPResponse::Error(TEXT("Provide the Blueprint path"));
	if (Action == TEXT("instance"))
	{
		FString ObjectPath;
		Params->TryGetStringField(TEXT("instance"), ObjectPath);
		auto* Instance = FindObject<UObject>(nullptr, *ObjectPath);
		if (!Instance || !Blueprint->GeneratedClass || !Instance->IsA(Blueprint->GeneratedClass)
			|| !Instance->GetWorld() || Instance->GetWorld()->WorldType != EWorldType::PIE)
		{
			return MCPResponse::Error(TEXT("Choose a live PIE object path of this Blueprint class"));
		}
		Blueprint->SetObjectBeingDebugged(Instance);
		Result->SetStringField(TEXT("instance"), Instance->GetPathName());
		return MCPResponse::Ok(Result);
	}

	FString GraphName = TEXT("EventGraph"), NodeId;
	Params->TryGetStringField(TEXT("graph"), GraphName);
	Params->TryGetStringField(TEXT("node"), NodeId);
	const auto* Graph = FindGraphByName(Blueprint, GraphName, Error);
	auto* Node = Graph ? MCPNodeAddress::Resolve(*Graph, NodeId, MCPNodeAddress::EAddressMode::Patch, &Error) : nullptr;
	if (!Node) return MCPResponse::Error(TEXT("debug_node_not_found: ") + Error);

	if (Action == TEXT("breakpoint") || Action == TEXT("remove-breakpoint") || Action == TEXT("disable-breakpoint"))
	{
		auto* Existing = FKismetDebugUtilities::FindBreakpointForNode(Node, Blueprint);
		if (Action == TEXT("remove-breakpoint")) FKismetDebugUtilities::RemoveBreakpointFromNode(Node, Blueprint);
		else if (Existing) FKismetDebugUtilities::SetBreakpointEnabled(*Existing, Action == TEXT("breakpoint"));
		else if (Action == TEXT("breakpoint")) FKismetDebugUtilities::CreateBreakpoint(Blueprint, Node);
		Existing = FKismetDebugUtilities::FindBreakpointForNode(Node, Blueprint);
		Result->SetBoolField(TEXT("breakpoint"), Existing != nullptr);
		Result->SetBoolField(TEXT("enabled"), Existing && Existing->IsEnabled());
		if (Existing) Result->SetBoolField(TEXT("canHit"), FKismetDebugUtilities::IsBreakpointValid(*Existing));
		return MCPResponse::Ok(Result);
	}
	FString PinName;
	Params->TryGetStringField(TEXT("pin"), PinName);
	FGuid PinId;
	const bool bHasPinId = FGuid::Parse(PinName, PinId);
	UEdGraphPin* Pin = nullptr;
	for (auto* Candidate : Node->Pins)
	{
		if (Candidate && (Candidate->PinName.ToString().Equals(PinName, ESearchCase::IgnoreCase)
			|| (bHasPinId && Candidate->PinId == PinId)))
		{
			if (Pin) return MCPResponse::Error(TEXT("debug_pin_ambiguous: use a pin GUID"));
			Pin = Candidate;
		}
	}
	if (!Pin) return MCPResponse::Error(TEXT("debug_pin_not_found: ") + PinName);
	if (Action == TEXT("read-pin"))
	{
		Result->SetStringField(TEXT("pin"), Pin->PinName.ToString());
		Result->SetStringField(TEXT("pinId"), Pin->PinId.ToString(EGuidFormats::Digits));
		UObject* Instance = Blueprint->GetObjectBeingDebugged();
		Result->SetStringField(TEXT("instance"), GetPathNameSafe(Instance));
		if (!IsValid(Instance) || !Instance->GetWorld() || Instance->GetWorld()->WorldType != EWorldType::PIE)
		{
			Result->SetStringField(TEXT("status"), TEXT("no_debug_object"));
			return MCPResponse::Ok(Result);
		}
		if (Pin->IsPendingKill() || Pin->bOrphanedPin || Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
		{
			Result->SetStringField(TEXT("status"), TEXT("not_watchable"));
			return MCPResponse::Ok(Result);
		}
		FString Value;
		const auto Status = FKismetDebugUtilities::GetWatchText(Value, Blueprint, Instance, Pin);
		Result->SetStringField(TEXT("status"), PinValueStatus(Status));
		if (Status == FKismetDebugUtilities::EWTR_Valid)
		{
			Result->SetStringField(TEXT("value"), Value);
		}
		return MCPResponse::Ok(Result);
	}
	if (Action == TEXT("watch") && !FKismetDebugUtilities::IsPinBeingWatched(Blueprint, Pin))
	{
		if (!FKismetDebugUtilities::CanWatchPin(Blueprint, Pin)) return MCPResponse::Error(TEXT("This pin cannot be watched"));
		FKismetDebugUtilities::TogglePinWatch(Blueprint, Pin);
	}
	else if (Action == TEXT("unwatch"))
	{
		FKismetDebugUtilities::RemovePinWatch(Blueprint, Pin);
	}
	else if (Action != TEXT("watch")) return MCPResponse::Error(TEXT("invalid_debug_action"));
	Result->SetBoolField(TEXT("watched"), FKismetDebugUtilities::IsPinBeingWatched(Blueprint, Pin));
	return MCPResponse::Ok(Result);
}
