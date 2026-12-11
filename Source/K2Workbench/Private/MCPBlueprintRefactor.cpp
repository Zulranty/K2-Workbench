#include "MCPCommandHandler.h"

#include "Algo/Count.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "DiffUtils.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphUtilities.h"
#include "EdGraphSchema_K2.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/Engine.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "HAL/FileManager.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CallParentFunction.h"
#include "K2Node_Composite.h"
#include "K2Node_CreateDelegate.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_Event.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_MacroInstance.h"
#include "K2Node_Self.h"
#include "K2Node_Timeline.h"
#include "K2Node_Tunnel.h"
#include "K2Node_VariableGet.h"
#include "MCPBlueprintEdit.h"
#include "MCPNodeAddress.h"
#include "MCPResponse.h"
#include "Kismet2/Kismet2NameValidators.h"
#include "Misc/OutputDeviceNull.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/SecureHash.h"
#include "Modules/ModuleManager.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectIterator.h"

namespace
{
	struct FOriginalComponent
	{
		TStrongObjectPtr<USCS_Node> Node;
		TStrongObjectPtr<UActorComponent> Template;
		TStrongObjectPtr<UActorComponent> Defaults;
		TWeakObjectPtr<UBlueprint> ComponentBlueprint;
		FName Name;
		FGuid Guid;
		FName LocalParent;
		FName ExternalParent;
		FName ExternalParentClass;
		FName Socket;
		bool bNativeParent;
	};

	TArray<FOriginalComponent> CaptureMigrationComponents(UBlueprint& Blueprint)
	{
		TArray<FOriginalComponent> Components;
		auto* Script = Blueprint.SimpleConstructionScript.Get();
		if (!Script) return Components;
		Script->SetFlags(RF_Transactional);
		Script->Modify();
		for (USCS_Node* Node : Script->GetAllNodes())
		{
			if (!Node || !Node->ComponentTemplate) continue;
			Node->SetFlags(RF_Transactional);
			Node->Modify();
			Node->ComponentTemplate->SetFlags(RF_Transactional);
			Node->ComponentTemplate->Modify();
			const auto* Parent = Script->FindParentNode(Node);
			auto* Template = Node->ComponentTemplate.Get();
			Components.Add({ TStrongObjectPtr<USCS_Node>(Node), TStrongObjectPtr<UActorComponent>(Template),
				TStrongObjectPtr<UActorComponent>(DuplicateObject<UActorComponent>(Template, GetTransientPackage())),
				UBlueprint::GetBlueprintFromClass(Template->GetClass()), Node->GetVariableName(), Node->VariableGuid,
				Parent ? Parent->GetVariableName() : NAME_None,
				Node->ParentComponentOrVariableName, Node->ParentComponentOwnerClassName, Node->AttachToName,
				Node->bIsParentComponentNative });
		}
		return Components;
	}

	FString Field(const FJsonObject& Object, const TCHAR* Key)
	{
		FString Value;
		Object.TryGetStringField(Key, Value);
		return Value;
	}

	bool ConnectWithoutDisplacing(UEdGraphPin* Output, UEdGraphPin* Input)
	{
		if (!Output || !Input) return false;
		const auto* Schema = GetDefault<UEdGraphSchema_K2>();
		if (Output->LinkedTo.Contains(Input)) return true;
		return Schema->CanCreateConnection(Output, Input).Response == CONNECT_RESPONSE_MAKE
			&& Schema->TryCreateConnection(Output, Input);
	}

	struct FFunctionCaller
	{
		UBlueprint* Blueprint;
		UK2Node_CallFunction* Node;
		FName Receiver;
		bool bReceiverFromOldTarget = false;
	};

	bool IsOwnedFunction(const UBlueprint& Blueprint, const UFunction* Function)
	{
		return Function && (Function->GetOwnerClass() == Blueprint.GeneratedClass
			|| Function->GetOwnerClass() == Blueprint.SkeletonGeneratedClass);
	}

	bool IsSourceScope(const UBlueprint& Source, const UClass* Class)
	{
		return Class && ((Source.GeneratedClass && Class->IsChildOf(Source.GeneratedClass))
			|| (Source.SkeletonGeneratedClass && Class->IsChildOf(Source.SkeletonGeneratedClass)));
	}

	TSet<UBlueprint*> FunctionCandidates(UBlueprint& Source)
	{
		auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
		Registry.SearchAllAssets(true);
		TSet<UBlueprint*> Result{ &Source };
		TArray<FName> Packages{ Source.GetOutermost()->GetFName() };
		TSet<FName> Visited{ Packages[0] };
		for (int32 Index = 0; Index < Packages.Num(); ++Index)
		{
			TArray<FName> Referencers;
			Registry.GetReferencers(Packages[Index], Referencers, UE::AssetRegistry::EDependencyCategory::Package);
			for (FName Package : Referencers)
			{
				bool bSeen;
				Visited.Add(Package, &bSeen);
				if (bSeen) continue;
				TArray<FAssetData> Records;
				Registry.GetAssetsByPackageName(Package, Records);
				for (const auto& Record : Records)
				{
					const auto* Class = Record.GetClass(EResolveClass::Yes);
					if (!Class || !Class->IsChildOf<UBlueprint>()) continue;
					if (auto* BP = Cast<UBlueprint>(Record.GetAsset()))
					{
						Result.Add(BP);
						if (IsSourceScope(Source, BP->ParentClass)) Packages.AddUnique(Package);
					}
				}
			}
		}
		for (TObjectIterator<UBlueprint> It; It; ++It)
		{
			if (It->IsAsset() && It->GetOutermost()->IsDirty()) Result.Add(*It);
		}
		return Result;
	}

	bool IsReceiverClass(const UClass* Candidate, const UClass* Target)
	{
		const auto* TargetBlueprint = UBlueprint::GetBlueprintFromClass(Target);
		for (auto* Class = Candidate; Class; Class = Class->GetSuperClass())
		{
			if (Class == Target || (TargetBlueprint && UBlueprint::GetBlueprintFromClass(Class) == TargetBlueprint)) return true;
		}
		return false;
	}

	FName ReceiverProperty(const UClass* Scope, const UClass* Target, FName Hint)
	{
		if (!Scope || !Target) return NAME_None;
		FName Found;
		for (TFieldIterator<FObjectPropertyBase> It(Scope); It; ++It)
		{
			if (!IsReceiverClass(It->PropertyClass, Target) || It->ArrayDim != 1
				|| !It->HasAnyPropertyFlags(CPF_BlueprintVisible) || (It->GetFName() != Hint && !Hint.IsNone())) continue;
			if (!Found.IsNone()) return NAME_None;
			Found = It->GetFName();
		}
		return Found;
	}

	void InspectFunctionCallers(UBlueprint& Source, FName Function, UBlueprint* Target, const FString& Receiver,
		TArray<FFunctionCaller>& Calls, TArray<FString>& Blockers)
	{
		const auto Candidates = FunctionCandidates(Source);
		for (auto* Blueprint : Candidates)
		{
			TArray<UEdGraph*> Graphs;
			Blueprint->GetAllGraphs(Graphs);
			for (auto* Graph : Graphs)
			{
				if (!Graph) continue;
				if (Blueprint != &Source && Blueprint->FunctionGraphs.Contains(Graph) && Graph->GetFName() == Function
					&& IsSourceScope(Source, Blueprint->ParentClass))
				{
					Blockers.Add(TEXT("Override: ") + Graph->GetPathName());
				}
				for (UEdGraphNode* Node : Graph->Nodes)
				{
					if (auto* Delegate = Cast<UK2Node_CreateDelegate>(Node); Delegate && Delegate->GetFunctionName() == Function
						&& IsSourceScope(Source, Delegate->GetScopeClass()))
					{
						Blockers.Add(TEXT("Delegate binding: ") + Node->GetPathName());
					}
					auto* Call = Cast<UK2Node_CallFunction>(Node);
					if (!Call || Call->FunctionReference.GetMemberName() != Function) continue;
					const auto* Resolved = Call->GetTargetFunction();
					if (!IsOwnedFunction(Source, Resolved))
					{
						if (!Resolved && IsSourceScope(Source, Call->FunctionReference.GetMemberParentClass(Blueprint->GeneratedClass)))
							Blockers.Add(TEXT("Unresolved caller: ") + Node->GetPathName());
						continue;
					}
					auto& Site = Calls.Add_GetRef({ Blueprint, Call });
					if (!Target) continue;
					if (!Blueprint->GetOutermost()->GetName().StartsWith(TEXT("/Game/"))
						|| Call->IsA<UK2Node_CallParentFunction>())
					{
						Blockers.Add(TEXT("Caller requires manual migration: ") + Node->GetPathName());
						continue;
					}
					const auto* OldSelf = Call->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input);
					if (Blueprint == Target && Receiver.IsEmpty() && (!OldSelf || OldSelf->LinkedTo.IsEmpty())) continue;
					if (OldSelf && !OldSelf->LinkedTo.IsEmpty())
					{
						Site.Receiver = ReceiverProperty(Source.SkeletonGeneratedClass, Target->GeneratedClass, FName(*Receiver));
						Site.bReceiverFromOldTarget = !Site.Receiver.IsNone() && OldSelf->LinkedTo.Num() == 1;
						if (!Site.bReceiverFromOldTarget) Site.Receiver = NAME_None;
					}
					else
					{
						Site.Receiver = ReceiverProperty(Blueprint->SkeletonGeneratedClass, Target->GeneratedClass, FName(*Receiver));
					}
					if (Site.Receiver.IsNone()) Blockers.Add(TEXT("No unique typed receiver for ") + Node->GetPathName());
				}
			}
		}
		Calls.Sort([](const FFunctionCaller& A, const FFunctionCaller& B) { return A.Node->GetPathName() < B.Node->GetPathName(); });
	}

	void InspectFunctionBody(UEdGraph& Graph, const UBlueprint& Source, UBlueprint& Target, TArray<FString>& Blockers)
	{
		if (!Graph.SubGraphs.IsEmpty())
			Blockers.Add(TEXT("Expand nested graphs in the function before moving it"));
		for (UEdGraphNode* Node : Graph.Nodes)
		{
			if (!Node) continue;
			if (Node->IsA<UK2Node_Self>() || Node->IsA<UK2Node_CallParentFunction>() || Node->IsA<UK2Node_CreateDelegate>())
			{
				Blockers.Add(TEXT("Depends on the old Blueprint context: ") + Node->GetName());
			}
			auto* Variable = Cast<UK2Node_Variable>(Node);
			if (Variable && !Variable->VariableReference.IsLocalScope() && Variable->VariableReference.IsSelfContext())
			{
				const FName Member = Variable->VariableReference.GetMemberName();
				const FProperty* Original = Source.GeneratedClass ? Source.GeneratedClass->FindPropertyByName(Member) : nullptr;
				if (!Original || Target.GeneratedClass->FindPropertyByName(Member) != Original)
					Blockers.Add(TEXT("Depends on a member of the old owner: ") + Member.ToString());
			}
			if (auto* Macro = Cast<UK2Node_MacroInstance>(Node); Macro && Macro->GetMacroGraph()
				&& Macro->GetMacroGraph()->IsIn(&Source))
			{
				Blockers.Add(TEXT("Depends on a macro of the old owner: ") + Macro->GetMacroGraph()->GetName());
			}
			if (auto* Call = Cast<UK2Node_CallFunction>(Node); Call && Call->FunctionReference.IsSelfContext())
			{
				const auto* Original = Call->GetTargetFunction();
				const auto* New = Target.GeneratedClass->FindFunctionByName(Call->FunctionReference.GetMemberName());
				if (!Original || New != Original)
					Blockers.Add(TEXT("Calls a function on the old owner: ") + Call->FunctionReference.GetMemberName().ToString());
			}
		}
	}

	TSharedRef<FJsonObject> DescribeFunctionMigration(const TArray<FFunctionCaller>& Calls, const TArray<FString>& Blockers)
	{
		const auto Result = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Rows, Problems;
		for (const auto& Site : Calls)
		{
			const auto Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("path"), Site.Blueprint->GetPathName());
			Entry->SetStringField(TEXT("graph"), Site.Node->GetGraph()->GetName());
			Entry->SetStringField(TEXT("node"), Site.Node->NodeGuid.ToString(EGuidFormats::Digits));
			if (!Site.Receiver.IsNone()) Entry->SetStringField(TEXT("receiver"), Site.Receiver.ToString());
			if (Site.bReceiverFromOldTarget) Entry->SetBoolField(TEXT("usesOldTarget"), true);
			Rows.Add(MakeShared<FJsonValueObject>(Entry));
		}
		for (const auto& Blocker : Blockers) Problems.Add(MakeShared<FJsonValueString>(Blocker));
		Result->SetArrayField(TEXT("callers"), MoveTemp(Rows));
		Result->SetArrayField(TEXT("blockers"), MoveTemp(Problems));
		return Result;
	}

	bool RebindMigratedCaller(FFunctionCaller& Site, UBlueprint& Source, const UFunction& Replacement, FString& Error)
	{
		auto* Call = Site.Node;
		auto* Graph = Call->GetGraph();
		Graph->SetFlags(RF_Transactional);
		Graph->Modify();
		Call->SetFlags(RF_Transactional);
		Call->Modify();
		for (auto* Pin : Call->Pins)
		{
			if (!Pin) continue;
			for (auto* Link : Pin->LinkedTo)
			{
				if (!Link) continue;
				Link->GetOwningNode()->SetFlags(RF_Transactional);
				Link->GetOwningNode()->Modify();
			}
		}
		auto* OldSelf = Call->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input);
		UEdGraphPin* OldReceiver = Site.bReceiverFromOldTarget && OldSelf ? OldSelf->LinkedTo[0] : nullptr;
		if (OldSelf)
		{
			OldSelf->BreakAllPinLinks();
		}
		TArray<TPair<FName, EEdGraphPinDirection>> Wired;
		for (const auto* Pin : Call->Pins)
		{
			if (Pin && !Pin->LinkedTo.IsEmpty()) Wired.Emplace(Pin->PinName, Pin->Direction);
		}
		Call->SetFromFunction(&Replacement);
		Call->ReconstructNode();
		for (const auto& Pin : Wired)
		{
			const auto* Current = Call->FindPin(Pin.Key, Pin.Value);
			if (!Current || Current->bOrphanedPin || Current->LinkedTo.IsEmpty())
			{
				Error = TEXT("Reconstructing the call would lose a wire on ") + Pin.Key.ToString();
				return false;
			}
		}
		if (Site.Receiver.IsNone()) return true;
		auto* Getter = NewObject<UK2Node_VariableGet>(Graph, NAME_None, RF_Transactional);
		Getter->NodePosX = Call->NodePosX - 220;
		Getter->NodePosY = Call->NodePosY + 100;
		Getter->CreateNewGuid();
		if (OldReceiver) Getter->VariableReference.SetExternalMember(Site.Receiver, Source.GeneratedClass);
		else Getter->VariableReference.SetSelfMember(Site.Receiver);
		Graph->AddNode(Getter, false, false);
		Getter->AllocateDefaultPins();
		if ((OldReceiver && !ConnectWithoutDisplacing(OldReceiver, Getter->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input)))
			|| !ConnectWithoutDisplacing(Getter->FindPin(Site.Receiver, EGPD_Output), Call->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input)))
		{
			Error = TEXT("Could not reconnect the destination receiver at ") + Call->GetPathName();
			return false;
		}
		return true;
	}
}

namespace
{
	FString BlueprintComponentState(const UBlueprint& Blueprint)
	{
		TArray<FString> Facts;
		if (const auto* Script = Blueprint.SimpleConstructionScript.Get())
		{
			for (USCS_Node* Node : Script->GetAllNodes())
			{
				if (!Node) continue;
				const auto* Parent = Script->FindParentNode(Node);
				Facts.Add(FString::Printf(TEXT("%s:%s:%d:%s:%s"), *Node->GetVariableName().ToString(),
					*GetNameSafe(Node->ComponentClass), Node->ComponentTemplate != nullptr,
					*(Parent ? Parent->GetVariableName() : Node->ParentComponentOrVariableName).ToString(),
					*Node->AttachToName.ToString()));
			}
		}
		Facts.Sort();
		return FString::Join(Facts, TEXT("\n"));
	}

	FString BlueprintGraphState(const UBlueprint& Blueprint)
	{
		TArray<UEdGraph*> Graphs;
		Blueprint.GetAllGraphs(Graphs);
		TArray<FString> Facts;
		for (const auto* Graph : Graphs)
		{
			if (!Graph) continue;
			const FString GraphPath = Graph->GetPathName(Graph->GetOutermost());
			Facts.Add(GraphPath);
			for (const UEdGraphNode* Node : Graph->Nodes)
			{
				if (!Node) continue;
				FString Line = GraphPath + TEXT(":") + Node->NodeGuid.ToString() + Node->GetClass()->GetName();
				if (const auto* Call = Cast<UK2Node_CallFunction>(Node))
				{
					Line += Call->FunctionReference.GetMemberName().ToString();
					if (!Call->FunctionReference.IsSelfContext())
						Line += GetNameSafe(Call->FunctionReference.GetMemberParentClass(Blueprint.GeneratedClass));
				}
				for (const auto* Pin : Node->Pins)
				{
					if (!Pin) continue;
					Line += FString::Printf(TEXT(";%s:%d:%s:%s"), *Pin->PinName.ToString(), int32(Pin->Direction),
						*Pin->PinType.PinCategory.ToString(), *Pin->GetDefaultAsString());
					TArray<FString> Connections;
					for (const auto* Link : Pin->LinkedTo)
					{
						if (Link) Connections.Add(Link->GetOwningNode()->NodeGuid.ToString() + Link->PinName.ToString());
					}
					Connections.Sort();
					Line += FString::Join(Connections, TEXT(","));
				}
				Facts.Add(MoveTemp(Line));
			}
		}
		Facts.Sort();
		return FString::Join(Facts, TEXT("\n"));
	}

	FString MigrationReceipt(const TArray<UBlueprint*>& Assets, const FString& Function, const FString& Name, const FString& Receiver)
	{
		FString State = Function + TEXT("\n") + Name + TEXT("\n") + Receiver;
		for (auto* Asset : Assets) State += TEXT("\n") + Asset->GetPathName() + BlueprintGraphState(*Asset);
		uint8 Hash[FSHA1::DigestSize];
		FSHA1::HashBuffer(*State, State.Len() * sizeof(TCHAR), Hash);
		return BytesToHex(Hash, UE_ARRAY_COUNT(Hash)).ToLower();
	}

	bool SamePackageFile(IFileManager& Manager, const FString& First, const FString& Second)
	{
		const int64 Size = Manager.FileSize(*First);
		if (Size < 0 || Size != Manager.FileSize(*Second)) return false;
		TUniquePtr<FArchive> A(Manager.CreateFileReader(*First));
		TUniquePtr<FArchive> B(Manager.CreateFileReader(*Second));
		if (!A || !B) return false;
		uint8 Left[8192], Right[8192];
		for (int64 Offset = 0; Offset < Size; Offset += sizeof(Left))
		{
			const int64 Count = FMath::Min<int64>(Size - Offset, sizeof(Left));
			A->Serialize(Left, Count);
			B->Serialize(Right, Count);
			if (A->IsError() || B->IsError() || FMemory::Memcmp(Left, Right, Count) != 0) return false;
		}
		return true;
	}

	bool SaveMigration(const TArray<UBlueprint*>& Assets, FJsonObject& Result, FString& Error)
	{
		struct FFileBackup
		{
			FString File;
			FString Backup;
			bool bExisted = false;
		};
		TArray<FFileBackup> Backup;
		TArray<FString> Files;
		auto& Manager = IFileManager::Get();
		const FString Nonce = FGuid::NewGuid().ToString(EGuidFormats::Digits);
		bool bKeepBackup = false;
		ON_SCOPE_EXIT
		{
			if (!bKeepBackup)
			{
				for (const auto& Entry : Backup)
					if (Entry.bExisted) Manager.Delete(*Entry.Backup, false, true);
			}
		};
		for (auto* Asset : Assets)
		{
			const FString Package = Asset->GetOutermost()->GetName();
			for (const TCHAR* Extension : {TEXT(".uasset"), TEXT(".uexp"), TEXT(".ubulk"), TEXT(".uptnl")})
			{
				const FString File = FPackageName::LongPackageNameToFilename(Package, Extension);
				const bool bExisted = Manager.FileExists(*File);
				if (FCString::Strcmp(Extension, TEXT(".uasset")) == 0)
				{
					if (!bExisted || Manager.IsReadOnly(*File))
					{
						Error = TEXT("Save the Blueprint first and make it writable: ") + Package;
						return false;
					}
					Files.Add(File);
				}
				const FString Copy = File + TEXT(".") + Nonce + TEXT(".tmp");
				if (bExisted && Manager.Copy(*Copy, *File) != COPY_OK)
				{
					Error = TEXT("Could not preserve ") + File;
					return false;
				}
				Backup.Add({ File, Copy, bExisted });
			}
		}
		FSavePackageArgs SaveArgs;
		SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
		// A sharing violation must return to the caller so the other packages can be
		// restored. The default save error device is GError, which can exit the editor.
		FOutputDeviceNull SaveError;
		SaveArgs.Error = &SaveError;
		SaveArgs.SaveFlags = SAVE_NoError;
		for (int32 Index = 0; Index < Assets.Num(); ++Index)
		{
			auto* Asset = Assets[Index];
			if (!UPackage::SavePackage(Asset->GetOutermost(), Asset, *Files[Index], SaveArgs))
			{
				Error = TEXT("Could not save ") + Asset->GetPathName();
				break;
			}
		}
		for (int32 Index = 0; Error.IsEmpty() && Index < Assets.Num(); ++Index)
		{
			const FString TempPackage = TEXT("/Temp/K2VerifyBlueprint/") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
			const FString CopyFile = FPackageName::LongPackageNameToFilename(TempPackage, TEXT(".uasset"));
			Manager.MakeDirectory(*FPaths::GetPath(CopyFile), true);
			// Blueprint verification opens an independent package and checks native, serialized graph state.
			const bool bCopied = Manager.Copy(*CopyFile, *Files[Index]) == COPY_OK;
			UPackage* Copy = bCopied ? DiffUtils::LoadPackageForDiff(FPackagePath::FromLocalPath(CopyFile),
				FPackagePath::FromLocalPath(Files[Index])) : nullptr;
			const auto* Saved = Copy ? FindObjectFast<UBlueprint>(Copy, Assets[Index]->GetFName()) : nullptr;
			if (!Saved || BlueprintGraphState(*Saved) != BlueprintGraphState(*Assets[Index]))
				Error = TEXT("Independent saved graph verification failed: ") + Assets[Index]->GetPathName();
			if (Copy) ResetLoaders(Copy);
			Manager.Delete(*CopyFile);
		}
		if (Error.IsEmpty())
		{
			Result.SetBoolField(TEXT("saved"), true);
			Result.SetBoolField(TEXT("verified"), true);
			return true;
		}
		TArray<TSharedPtr<FJsonValue>> Recovery;
		for (auto* Asset : Assets) ResetLoaders(Asset->GetOutermost());
		for (const auto& Entry : Backup)
		{
			const bool bRestored = Entry.bExisted
				? SamePackageFile(Manager, Entry.File, Entry.Backup) || Manager.Move(*Entry.File, *Entry.Backup, true)
				: !Manager.FileExists(*Entry.File) || Manager.Delete(*Entry.File, false);
			if (!bRestored)
			{
				bKeepBackup = true;
				Recovery.Add(MakeShared<FJsonValueString>(Entry.bExisted ? Entry.Backup : Entry.File));
			}
		}
		Result.SetBoolField(TEXT("diskRestored"), Recovery.IsEmpty());
		if (!Recovery.IsEmpty()) Result.SetArrayField(TEXT("recoveryFiles"), MoveTemp(Recovery));
		return false;
	}

	bool CompileMigration(const TArray<UBlueprint*>& Assets, FString& Error)
	{
		for (auto* Asset : Assets)
		{
			FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Asset);
			FKismetEditorUtilities::CompileBlueprint(Asset, EBlueprintCompileOptions::SkipSave | EBlueprintCompileOptions::SkipGarbageCollection);
			if (Asset->Status == BS_Error)
			{
				Error = TEXT("Blueprint compilation failed: ") + Asset->GetPathName();
				return false;
			}
		}
		return true;
	}

	bool RestoreMissingComponents(UBlueprint& Blueprint, const TArray<FOriginalComponent>& Components)
	{
		auto* Script = Blueprint.SimpleConstructionScript.Get();
		if (!Script) return Components.IsEmpty();
		const bool bWasDirty = Blueprint.GetOutermost()->IsDirty();
		const auto FindNode = [Script](FName Name) -> USCS_Node*
		{
			if (Name.IsNone()) return nullptr;
			for (USCS_Node* Node : Script->GetAllNodes())
				if (Node && Node->GetVariableName() == Name) return Node;
			return nullptr;
		};
		TArray<TPair<const FOriginalComponent*, USCS_Node*>> Missing;
		for (const auto& Entry : Components)
		{
			auto* Current = FindNode(Entry.Name);
			if (Current && Current->ComponentTemplate) continue;
			auto* Template = Entry.Template.Get();
			auto* Node = Current ? Current : Entry.Node.Get();
			const auto* ClassOwner = Entry.ComponentBlueprint.Get();
			auto* Defaults = Entry.Defaults.Get();
			UClass* Class = ClassOwner ? ClassOwner->GeneratedClass.Get() : Defaults ? Defaults->GetClass()->GetAuthoritativeClass() : nullptr;
			if (!Class || !Defaults) return false;
			if (!IsValid(Node) || Node->GetSCS() != Script || !IsValid(Template) || Template->GetClass() != Class)
			{
				auto* Created = Script->CreateNode(Class, Entry.Name);
				if (!Created || !Created->ComponentTemplate || (!Current && Created->GetVariableName() != Entry.Name)) return false;
				Template = Created->ComponentTemplate;
				UEngine::CopyPropertiesForUnrelatedObjects(Defaults, Template);
				Node = Current ? Current : Created;
				Node->VariableGuid = Entry.Guid;
			}
			Node->ComponentClass = Class;
			Node->ComponentTemplate = Template;
			if (!Current) Script->AddNode(Node);
			Missing.Emplace(&Entry, Node);
		}
		if (Missing.IsEmpty()) return true;
		for (const auto& Pair : Missing)
		{
			const auto* Entry = Pair.Key;
			auto* Node = Pair.Value;
			if (auto* Parent = FindNode(Entry->LocalParent); Parent && Script->FindParentNode(Node) != Parent)
			{
				Script->RemoveNode(Node, false);
				Parent->AddChildNode(Node);
			}
			Node->ParentComponentOrVariableName = Entry->ExternalParent;
			Node->ParentComponentOwnerClassName = Entry->ExternalParentClass;
			Node->AttachToName = Entry->Socket;
			Node->bIsParentComponentNative = Entry->bNativeParent;
		}
		FString Error;
		const bool bCompiled = CompileMigration({ &Blueprint }, Error);
		Blueprint.GetOutermost()->SetDirtyFlag(bWasDirty);
		return bCompiled;
	}

	TSharedRef<FJsonObject> MoveFunction(UBlueprint& Source, UBlueprint* Target, const FJsonObject& Params, bool bReferencesOnly)
	{
		const FName Function(*Field(Params, TEXT("functionName")));
		const auto* Match = Source.FunctionGraphs.FindByPredicate([Function](const UEdGraph* G)
			{ return G && G->GetFName() == Function; });
		auto* Graph = Match ? Match->Get() : nullptr;
		if (!Graph || !Source.GeneratedClass)
			return MCPResponse::Error(TEXT("owned_function_not_found: ") + Function.ToString());
		if (!bReferencesOnly && (!Target || Target == &Source || !Target->GeneratedClass))
			return MCPResponse::Error(TEXT("Select a different compiled destination Blueprint"));
		const auto* Original = Source.GeneratedClass->FindFunctionByName(Function);
		if (!Original) return MCPResponse::Error(TEXT("Compile the source function first"));
		FString Destination = Field(Params, TEXT("newName"));
		if (Destination.IsEmpty()) Destination = Function.ToString();
		const FName NewName(*Destination);
		const FString Receiver = Field(Params, TEXT("receiver"));
		TArray<FFunctionCaller> Calls;
		TArray<FString> Blockers;
		InspectFunctionCallers(Source, Function, Target, Receiver, Calls, Blockers);
		if (Target)
		{
			if ((Source.ParentClass && Source.ParentClass->FindFunctionByName(Function)) || Original->HasAnyFunctionFlags(FUNC_Static | FUNC_Net))
				Blockers.Add(TEXT("Inherited, static and RPC functions require explicit migration"));
			if (Target->GeneratedClass->FindFunctionByName(NewName) || Target->GeneratedClass->FindPropertyByName(NewName)
				|| !FName::IsValidXName(Destination, INVALID_OBJECTNAME_CHARACTERS))
				Blockers.Add(TEXT("The destination member name is invalid or already used"));
			InspectFunctionBody(*Graph, Source, *Target, Blockers);
		}
		const auto Result = DescribeFunctionMigration(Calls, Blockers);
		if (bReferencesOnly) return MCPResponse::Ok(Result);
		TArray<UBlueprint*> Assets{ &Source, Target };
		for (const auto& Site : Calls) Assets.AddUnique(Site.Blueprint);
		Assets.Sort([](const UBlueprint& A, const UBlueprint& B) { return A.GetPathName() < B.GetPathName(); });
		const FString Token = MigrationReceipt(Assets, Function.ToString(), Destination, Receiver);
		Result->SetStringField(TEXT("receipt"), Token);
		Result->SetStringField(TEXT("function"), Destination);
		bool bPreview = true, bSave = false;
		Params.TryGetBoolField(TEXT("preview"), bPreview);
		Params.TryGetBoolField(TEXT("save"), bSave);
		if (bPreview) return MCPResponse::Ok(Result);
		if (Field(Params, TEXT("receipt")) != Token || !Blockers.IsEmpty())
			return MCPResponse::Fail(Result, TEXT("function_migration_blocked"), TEXT("Review a fresh migration preview and resolve blockers"));
		for (const auto* Asset : Assets)
		{
			const auto* Package = Asset->GetOutermost();
			if (!Package->GetName().StartsWith(TEXT("/Game/")) || (bSave && Package->IsDirty()))
				return MCPResponse::Fail(Result, TEXT("function_migration_blocked"), TEXT("Save edited project Blueprints before requesting a multi-package save"));
		}

		FMCPBlueprintEdit Edit;
		if (!Edit.Begin(NSLOCTEXT("K2Workbench", "MoveBlueprintFunction", "MCP: Move Blueprint Function")))
			return MCPResponse::Error(TEXT("blueprint_not_editable: finish PIE and other transactions first"));
		TMap<UBlueprint*, FString> OriginalState, OriginalComponents;
		TMap<UBlueprint*, TArray<FOriginalComponent>> CapturedComponents;
		for (auto* Asset : Assets)
		{
			OriginalState.Add(Asset, BlueprintGraphState(*Asset));
			OriginalComponents.Add(Asset, BlueprintComponentState(*Asset));
			Edit.Modify(*Asset);
			CapturedComponents.Add(Asset, CaptureMigrationComponents(*Asset));
		}
		FString Error;
		Graph->Modify();
		auto* Clone = FEdGraphUtilities::CloneGraph(Graph, Target);
		if (!Clone || !Clone->Rename(*Destination, Target, REN_Test)
			|| !Clone->Rename(*Destination, Target, REN_DontCreateRedirectors))
		{
			Error = TEXT("Could not clone the graph into the destination");
		}
		else
		{
			Clone->SetFlags(RF_Transactional);
			for (UEdGraphNode* Node : Clone->Nodes)
			{
				if (auto* Terminator = Cast<UK2Node_FunctionTerminator>(Node);
					Terminator && Terminator->FunctionReference.GetMemberName() == Function)
					Terminator->FunctionReference.SetMemberName(NewName);
				if (auto* Entry = Cast<UK2Node_FunctionEntry>(Node); Entry && Entry->CustomGeneratedFunctionName == Function)
					Entry->CustomGeneratedFunctionName = NewName;
			}
			Target->FunctionGraphs.Add(Clone);
			CompileMigration({ Target }, Error);
			const auto* Replacement = Target->GeneratedClass ? Target->GeneratedClass->FindFunctionByName(NewName) : nullptr;
			if (Error.IsEmpty() && !Replacement) Error = TEXT("The destination did not generate the copied function signature");
			for (auto& Site : Calls)
			{
				if (!Error.IsEmpty() || !RebindMigratedCaller(Site, Source, *Replacement, Error)) break;
			}
		}
		if (Error.IsEmpty())
		{
			const auto Request = MakeShared<FJsonObject>();
			const auto DeleteParams = MakeShared<FJsonObject>();
			Request->SetStringField(TEXT("cmd"), TEXT("remove_function"));
			DeleteParams->SetStringField(TEXT("path"), Source.GetPathName());
			DeleteParams->SetStringField(TEXT("functionName"), Function.ToString());
			DeleteParams->SetBoolField(TEXT("force"), true);
			Request->SetObjectField(TEXT("params"), DeleteParams);
			const auto Removed = FMCPCommandHandler::Dispatch(Request);
			if (!Removed->GetBoolField(TEXT("ok"))) Error = Removed->GetStringField(TEXT("error"));
			else
			{
				auto Callers = Assets;
				if (!Calls.ContainsByPredicate([Target](const auto& Site) { return Site.Blueprint == Target; }))
					Callers.Remove(Target);
				CompileMigration(Callers, Error);
			}
		}
		for (const auto& Entry : OriginalComponents)
		{
			if (Error.IsEmpty() && BlueprintComponentState(*Entry.Key) != Entry.Value)
				Error = TEXT("Compiling the migration changed the construction script: ") + Entry.Key->GetPathName();
		}
		if (Error.IsEmpty() && bSave) SaveMigration(Assets, *Result, Error);
		if (!Error.IsEmpty())
		{
			auto Recompile = Assets;
			Recompile.Remove(Target);
			Recompile.Add(Target);
			bool bRestored = Edit.RollBack(Recompile);
			// Reinstancing a component class can drop a dependent SCS node after Undo.
			for (const auto& Entry : CapturedComponents)
				bRestored &= RestoreMissingComponents(*Entry.Key, Entry.Value);
			TArray<TSharedPtr<FJsonValue>> Mismatches;
			for (const auto& Entry : OriginalState)
			{
				const FString Components = BlueprintComponentState(*Entry.Key);
				if (BlueprintGraphState(*Entry.Key) == Entry.Value && Components == OriginalComponents.FindChecked(Entry.Key)) continue;
				bRestored = false;
				const auto Item = MakeShared<FJsonObject>();
				Item->SetStringField(TEXT("path"), Entry.Key->GetPathName());
				Item->SetStringField(TEXT("expectedComponents"), OriginalComponents.FindChecked(Entry.Key));
				Item->SetStringField(TEXT("actualComponents"), Components);
				Mismatches.Add(MakeShared<FJsonValueObject>(Item));
			}
			if (!Mismatches.IsEmpty()) Result->SetArrayField(TEXT("rollbackMismatches"), MoveTemp(Mismatches));
			Result->SetBoolField(TEXT("rolledBack"), bRestored);
			return MCPResponse::Fail(Result, TEXT("function_migration_failed"), Error);
		}
		Edit.Commit();
		Result->SetNumberField(TEXT("rebound"), Calls.Num());
		if (!bSave) Result->SetBoolField(TEXT("saved"), false);
		return MCPResponse::Ok(Result);
	}
}

namespace
{
	struct FExtractionPort
	{
		UEdGraphPin* Representative;
		TArray<UEdGraphPin*> Peers;
		FName Name;
		UEdGraphPin* Boundary = nullptr;

		bool IsExec() const { return Representative->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec; }
	};

	void AddExtractionPort(TArray<FExtractionPort>& Ports, UEdGraphPin* Representative, UEdGraphPin* Peer)
	{
		if (auto* Existing = Ports.FindByPredicate([Representative](const auto& Port) { return Port.Representative == Representative; }))
			Existing->Peers.AddUnique(Peer);
		else Ports.Add({ Representative, { Peer }, NAME_None });
	}

	void DescribeExtractionPorts(TArray<FExtractionPort>& Ports,
		bool bInbound, bool bFunction, FJsonObject& Report)
	{
		TArray<TSharedPtr<FJsonValue>> Descriptions;
		for (int32 Index = 0; Index < Ports.Num(); ++Index)
		{
			auto& Port = Ports[Index];
			Port.Name = bFunction && Port.IsExec()
				? (bInbound ? UEdGraphSchema_K2::PN_Execute : UEdGraphSchema_K2::PN_Then)
				: FName(*FString::Printf(TEXT("%s_%d"), bInbound ? TEXT("Input") : TEXT("Output"), Index + 1));
			const auto Item = MakeShared<FJsonObject>();
			Item->SetStringField(TEXT("name"), Port.Name.ToString());
			Item->SetStringField(TEXT("originalPin"), Port.Representative->PinName.ToString());
			Item->SetStringField(TEXT("type"), Port.Representative->PinType.PinCategory.ToString());
			Item->SetNumberField(TEXT("links"), Port.Peers.Num());
			Descriptions.Add(MakeShared<FJsonValueObject>(Item));
		}
		Report.SetArrayField(bInbound ? TEXT("inputs") : TEXT("outputs"), Descriptions);
	}

	bool ConfigureExtractionPorts(TArray<FExtractionPort>& Ports, UK2Node_EditablePinBase& Boundary, bool bInbound, bool bFunction)
	{
		const auto Direction = bInbound ? EGPD_Output : EGPD_Input;
		for (auto& Port : Ports)
		{
			if (bFunction && Port.IsExec())
				Port.Boundary = Boundary.FindPin(bInbound ? UEdGraphSchema_K2::PN_Then : UEdGraphSchema_K2::PN_Execute);
			else
			{
				FText TypeError;
				const auto& Type = Port.Representative->PinType;
				if (!Boundary.CanCreateUserDefinedPin(Type, Direction, TypeError)) return false;
				Port.Boundary = Boundary.CreateUserDefinedPin(Port.Name, Type, Direction);
			}
			if (!Port.Boundary) return false;
		}
		return true;
	}

	bool ConnectExtractionPorts(TArray<FExtractionPort>& Ports, UEdGraphNode& Gateway, bool bInbound)
	{
		for (const auto& Port : Ports)
		{
			auto* GatewayPin = Gateway.FindPin(Port.Name, bInbound ? EGPD_Input : EGPD_Output);
			if (bInbound ? !ConnectWithoutDisplacing(Port.Representative, GatewayPin)
				: !ConnectWithoutDisplacing(Port.Representative, Port.Boundary)) return false;
			for (auto* Peer : Port.Peers)
			{
				if (!ConnectWithoutDisplacing(bInbound ? Port.Boundary : GatewayPin, Peer)) return false;
			}
		}
		return true;
	}

	TSharedRef<FJsonObject> ExtractBlueprintSelection(UBlueprint& Blueprint, const FJsonObject& Params)
	{
		const FString WantedGraph = Field(Params, TEXT("graph"));
		const FString Kind = Field(Params, TEXT("kind"));
		const FString Name = Field(Params, TEXT("newName"));
		const bool bFunction = Kind == TEXT("function");
		const bool bMacro = Kind == TEXT("macro");
		bool bPreview = true;
		Params.TryGetBoolField(TEXT("preview"), bPreview);
		const TArray<TSharedPtr<FJsonValue>>* Addresses = nullptr;
		if ((!bFunction && !bMacro && Kind != TEXT("collapsed")) || Name.IsEmpty()
			|| FKismetNameValidator(&Blueprint).IsValid(Name) != EValidatorResult::Ok
			|| !Params.TryGetArrayField(TEXT("nodes"), Addresses) || Addresses->IsEmpty() || Addresses->Num() > 200)
			return MCPResponse::Error(TEXT("invalid_extraction: provide a new name, kind and 1-200 node IDs"));
		TArray<UEdGraph*> Graphs;
		Blueprint.GetAllGraphs(Graphs);
		auto* const* Match = Graphs.FindByPredicate([&WantedGraph](const auto* Graph) {
			return Graph && Graph->GetName() == (WantedGraph.IsEmpty() ? TEXT("EventGraph") : WantedGraph);
		});
		auto* Source = Match ? *Match : nullptr;
		if (!Source || !Source->GetSchema()->IsA<UEdGraphSchema_K2>())
			return MCPResponse::Error(TEXT("extraction_graph_not_found"));
		const bool bFunctionGraph = Source->GetSchema()->GetGraphType(Source) == GT_Function;
		if (bMacro && bFunctionGraph)
			return MCPResponse::Error(TEXT("invalid_extraction: Unreal cannot place macro calls inside a function graph"));

		FString Error;
		TArray<UEdGraphNode*> Selection;
		for (const auto& Address : *Addresses)
		{
			FString Id;
			auto* Node = Address && Address->TryGetString(Id)
				? MCPNodeAddress::Resolve(*Source, Id, MCPNodeAddress::EAddressMode::Patch, &Error) : nullptr;
			if (!Node || !Node->CanUserDeleteNode() || Node->IsA<UK2Node_Event>() || Node->IsA<UK2Node_Tunnel>()
				|| Node->IsA<UK2Node_FunctionEntry>() || Node->IsA<UK2Node_FunctionResult>() || Node->IsA<UK2Node_Timeline>())
				return MCPResponse::Error(TEXT("invalid_extraction_node: ") + Id);
			if (const auto* Variable = Cast<UK2Node_Variable>(Node); (bFunction || bMacro) && Variable && Variable->VariableReference.IsLocalScope())
				return MCPResponse::Error(TEXT("extraction_depends_on_local: leave the local variable outside and pass its value through a boundary pin"));
			Selection.AddUnique(Node);
		}

		TArray<FExtractionPort> Inputs, Outputs;
		bool bHasExec = false;
		for (const auto* Node : Selection)
		{
			for (auto* Pin : Node->Pins)
			{
				bHasExec |= Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec;
				for (auto* Link : Pin->LinkedTo)
				{
					if (Selection.Contains(Link->GetOwningNode())) continue;
					if (Pin->ParentPin || Link->ParentPin)
						return MCPResponse::Error(TEXT("extraction_split_boundary: recombine the boundary pin first"));
					if (Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Wildcard
						|| Link->PinType.PinCategory == UEdGraphSchema_K2::PC_Wildcard)
						return MCPResponse::Error(TEXT("extraction_wildcard_boundary: resolve the type before extracting"));
					if (Pin->Direction == EGPD_Input) AddExtractionPort(Inputs, Link, Pin);
					else AddExtractionPort(Outputs, Pin, Link);
				}
			}
		}
		if (bFunction)
		{
			const auto ExecInputs = Algo::CountIf(Inputs, [](const auto& Port) { return Port.IsExec(); });
			const auto ExecOutputs = Algo::CountIf(Outputs, [](const auto& Port) { return Port.IsExec(); });
			if ((bHasExec && (ExecInputs != 1 || ExecOutputs > 1)) || (!bHasExec && Outputs.IsEmpty()))
				return MCPResponse::Error(TEXT("extraction_function_boundary: select one execution entry and at most one exit, or a pure selection with an output"));
		}

		const auto Result = MakeShared<FJsonObject>();
		DescribeExtractionPorts(Inputs, true, bFunction, *Result);
		DescribeExtractionPorts(Outputs, false, bFunction, *Result);
		Result->SetNumberField(TEXT("selected"), Selection.Num());
		Result->SetBoolField(TEXT("saved"), false);
		if (bPreview)
		{
			Result->SetStringField(TEXT("graph"), Name);
			Result->SetBoolField(TEXT("preview"), true);
			return MCPResponse::Ok(Result);
		}

		FMCPBlueprintEdit Edit;
		if (!Edit.Begin(NSLOCTEXT("K2Workbench", "ExtractBlueprintNodes", "MCP: Extract Blueprint Nodes")))
			return MCPResponse::Error(TEXT("blueprint_not_editable: finish PIE and other transactions first"));
		Edit.Modify(Blueprint);
		Source->Modify();
		auto Fail = [&Edit, &Result](const FString& Reason)
		{
			Result->SetBoolField(TEXT("rolledBack"), Edit.RollBack());
			return MCPResponse::Fail(Result, TEXT("blueprint_extraction_failed"), Reason);
		};

		UEdGraph* Destination = nullptr;
		UK2Node_EditablePinBase* Entry = nullptr;
		UK2Node_EditablePinBase* Exit = nullptr;
		UEdGraphNode* Gateway = nullptr;
		if (bFunction || bMacro)
		{
			Destination = FBlueprintEditorUtils::CreateNewGraph(&Blueprint, FName(*Name), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			if (bFunction)
			{
				FBlueprintEditorUtils::AddFunctionGraph<UClass>(&Blueprint, Destination, true, nullptr);
				TArray<UK2Node_FunctionEntry*> Entries;
				Destination->GetNodesOfClass(Entries);
				if (Entries.Num() != 1) return Fail(TEXT("Could not create the function entry"));
				Entry = Entries[0];
				if (!bHasExec) Entries[0]->AddExtraFlags(FUNC_BlueprintPure);
				Exit = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Entry);
				if (auto* Then = Entry->FindPin(UEdGraphSchema_K2::PN_Then))
				{
					if (auto* Execute = Exit ? Exit->FindPin(UEdGraphSchema_K2::PN_Execute) : nullptr)
						Then->BreakLinkTo(Execute);
				}
			}
			else
			{
				FBlueprintEditorUtils::AddMacroGraph(&Blueprint, Destination, true, nullptr);
				TArray<UK2Node_Tunnel*> Tunnels;
				Destination->GetNodesOfClass(Tunnels);
				for (auto* Tunnel : Tunnels)
				{
					if (Tunnel->bCanHaveOutputs) Entry = Tunnel;
					else if (Tunnel->bCanHaveInputs) Exit = Tunnel;
				}
			}
		}
		else
		{
			FGraphNodeCreator<UK2Node_Composite> Creator(*Source);
			auto* Composite = Creator.CreateNode();
			Creator.Finalize();
			Composite->OnRenameNode(Name);
			Destination = Composite->BoundGraph;
			Source->SubGraphs.AddUnique(Destination);
			Entry = Composite->GetInputSink();
			Exit = Composite->GetOutputSource();
			Gateway = Composite;
		}
		if (!Entry || !Exit || !Destination) return Fail(TEXT("Could not create boundary nodes"));
		Destination->Modify();
		Entry->Modify();
		Exit->Modify();
		for (auto* Node : Selection)
		{
			if (!Node->CanPasteHere(Destination)) return Fail(TEXT("Unreal does not permit this node in the destination: ") + Node->GetName());
			const auto* Call = Cast<UK2Node_CallFunction>(Node);
			if (const auto* Function = Call ? Call->GetTargetFunction() : nullptr;
				bFunction && Function && Function->HasMetaData(FBlueprintMetadata::MD_Latent))
				return Fail(TEXT("Latent calls cannot be moved into a function"));
		}
		if (!ConfigureExtractionPorts(Inputs, *Entry, true, bFunction)
			|| !ConfigureExtractionPorts(Outputs, *Exit, false, bFunction))
			return Fail(TEXT("The destination does not support a boundary pin type"));

		const FVector2D Place(Selection[0]->NodePosX, Selection[0]->NodePosY);
		int32 Right = 240;
		TMap<const UEdGraphPin*, UEdGraphPin*> CopiedPins;
		for (auto* Node : Selection)
		{
			// Keep the source nodes' outer unchanged. Undo can then restore them even after the
			// new graph has been detached by the Blueprint transaction.
			auto* Copy = DuplicateObject<UEdGraphNode>(Node, Destination);
			if (!Copy || Copy->Pins.Num() != Node->Pins.Num()) return Fail(TEXT("Could not copy node ") + Node->GetName());
			Copy->SetFlags(RF_Transactional);
			Destination->Nodes.Add(Copy);
			Copy->NodePosX -= static_cast<int32>(Place.X) - 280;
			Copy->NodePosY -= static_cast<int32>(Place.Y);
			Right = FMath::Max(Right, Copy->NodePosX + FMath::Max(Copy->NodeWidth, 240));
			for (int32 Index = 0; Index < Node->Pins.Num(); ++Index)
			{
				const auto* Original = Node->Pins[Index];
				auto* Duplicated = Copy->Pins[Index];
				if (!Original || !Duplicated || Original->PinName != Duplicated->PinName || Original->Direction != Duplicated->Direction)
					return Fail(TEXT("Could not map pins on ") + Node->GetName());
				Duplicated->LinkedTo.Reset();
				CopiedPins.Add(Original, Duplicated);
			}
		}
		for (const auto& Pair : CopiedPins)
		{
			if (Pair.Key->Direction != EGPD_Output) continue;
			for (const auto* Link : Pair.Key->LinkedTo)
			{
				if (auto* Duplicate = CopiedPins.FindRef(Link)) Pair.Value->MakeLinkTo(Duplicate);
			}
		}
		for (auto* Ports : { &Inputs, &Outputs })
		{
			for (auto& Port : *Ports)
			{
				Port.Representative->GetOwningNode()->SetFlags(RF_Transactional);
				Port.Representative->GetOwningNode()->Modify();
				for (auto*& Peer : Port.Peers)
				{
					Peer->GetOwningNode()->SetFlags(RF_Transactional);
					Peer->GetOwningNode()->Modify();
					Port.Representative->BreakLinkTo(Peer);
					if (auto* Copy = CopiedPins.FindRef(Peer)) Peer = Copy;
				}
				if (auto* Copy = CopiedPins.FindRef(Port.Representative)) Port.Representative = Copy;
			}
		}
		for (auto* Node : Selection)
		{
			Node->SetFlags(RF_Transactional);
			Node->Modify();
			Source->RemoveNode(Node);
		}
		Exit->NodePosX = Right + 160;
		if (bFunction)
		{
			FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Blueprint);
			const auto* Function = Blueprint.SkeletonGeneratedClass ? Blueprint.SkeletonGeneratedClass->FindFunctionByName(FName(*Name)) : nullptr;
			if (!Function) return Fail(TEXT("Unreal did not generate the extracted function signature"));
			FGraphNodeCreator<UK2Node_CallFunction> Creator(*Source);
			auto* Call = Creator.CreateNode();
			Call->SetFromFunction(Function);
			Creator.Finalize();
			Gateway = Call;
		}
		else if (bMacro)
		{
			FGraphNodeCreator<UK2Node_MacroInstance> Creator(*Source);
			auto* Macro = Creator.CreateNode();
			Macro->SetMacroGraph(Destination);
			Creator.Finalize();
			Gateway = Macro;
		}
		else
		{
			Gateway->ReconstructNode();
		}
		Gateway->NodePosX = static_cast<int32>(Place.X);
		Gateway->NodePosY = static_cast<int32>(Place.Y);
		if (!ConnectExtractionPorts(Inputs, *Gateway, true) || !ConnectExtractionPorts(Outputs, *Gateway, false))
			return Fail(TEXT("Unreal declined a boundary connection"));
		if (!CompileMigration({ &Blueprint }, Error)) return Fail(Error);
		Result->SetStringField(TEXT("graph"), Destination->GetName());
		Result->SetStringField(TEXT("node"), Gateway->NodeGuid.ToString(EGuidFormats::Digits));
		Result->SetNumberField(TEXT("moved"), Selection.Num());
		Edit.Commit();
		return MCPResponse::Ok(Result);
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleBlueprintRefactor(const TSharedPtr<FJsonObject>& Params)
{
	if (!Params) return MCPResponse::Error(TEXT("invalid_blueprint_refactor"));
	const FString Action = Field(*Params, TEXT("action"));
	FString Error;
	auto* Source = LoadBlueprintByPath(Field(*Params, TEXT("path")), Error);
	if (!Source) return MCPResponse::Error(Error);
	if (Action == TEXT("extract")) return ExtractBlueprintSelection(*Source, *Params);
	if (Action == TEXT("references") || Action == TEXT("move-function"))
	{
		UBlueprint* Target = nullptr;
		const FString TargetPath = Field(*Params, TEXT("targetPath"));
		if (!TargetPath.IsEmpty()) Target = LoadBlueprintByPath(TargetPath, Error);
		if (!Target && !TargetPath.IsEmpty()) return MCPResponse::Error(Error);
		return MoveFunction(*Source, Target, *Params, Action == TEXT("references"));
	}
	return MCPResponse::Error(TEXT("invalid_blueprint_refactor_action"));
}
