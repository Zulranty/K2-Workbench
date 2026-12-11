#include "MCPCommandHandler.h"

#include "MCPResponse.h"

#include "Dom/JsonObject.h"
#include "Editor.h"
#include "Engine/Texture.h"
#include "MaterialEditingLibrary.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Misc/PackageName.h"
#include "ScopedTransaction.h"
#include "StaticParameterSet.h"

namespace
{
	using FParameterGetter = void (UMaterialInterface::*)(TArray<FMaterialParameterInfo>&, TArray<FGuid>&) const;

	struct FInstanceKind
	{
		const TCHAR* Name;
		EMaterialParameterType Type;
		FParameterGetter GetNames;
	};

	const FInstanceKind Kinds[] = {
		{TEXT("scalar"), EMaterialParameterType::Scalar, &UMaterialInterface::GetAllScalarParameterInfo},
		{TEXT("color"), EMaterialParameterType::Vector, &UMaterialInterface::GetAllVectorParameterInfo},
		{TEXT("texture"), EMaterialParameterType::Texture, &UMaterialInterface::GetAllTextureParameterInfo},
		{TEXT("switch"), EMaterialParameterType::StaticSwitch, &UMaterialInterface::GetAllStaticSwitchParameterInfo},
	};

	UMaterialInterface* LoadMaterialInterface(FString Path)
	{
		if (!Path.Contains(TEXT(".")))
		{
			Path += TEXT(".") + FPackageName::GetShortName(Path);
		}
		return LoadObject<UMaterialInterface>(nullptr, *Path);
	}

	const TCHAR* AssociationName(EMaterialParameterAssociation Association)
	{
		switch (Association)
		{
		case EMaterialParameterAssociation::LayerParameter: return TEXT("layer");
		case EMaterialParameterAssociation::BlendParameter: return TEXT("blend");
		default: return TEXT("global");
		}
	}

	TSharedRef<FJsonValue> InstanceValueJson(EMaterialParameterType Type, const FMaterialParameterValue& Value)
	{
		switch (Type)
		{
		case EMaterialParameterType::Scalar:
			return MakeShared<FJsonValueNumber>(Value.AsScalar());
		case EMaterialParameterType::Vector:
			{
				const FLinearColor ValueColor = Value.AsLinearColor();
				const auto Color = MakeShared<FJsonObject>();
				Color->SetNumberField(TEXT("r"), ValueColor.R);
				Color->SetNumberField(TEXT("g"), ValueColor.G);
				Color->SetNumberField(TEXT("b"), ValueColor.B);
				Color->SetNumberField(TEXT("a"), ValueColor.A);
				return MakeShared<FJsonValueObject>(Color);
			}
		case EMaterialParameterType::Texture:
			if (Value.Texture) return MakeShared<FJsonValueString>(Value.Texture->GetPathName());
			return MakeShared<FJsonValueNull>();
		case EMaterialParameterType::StaticSwitch:
			return MakeShared<FJsonValueBoolean>(Value.AsStaticSwitch());
		default:
			checkNoEntry();
			return MakeShared<FJsonValueNull>();
		}
	}

	TSharedRef<FJsonObject> DescribeInstanceValue(UMaterialInstanceConstant& Instance, const FInstanceKind& Kind,
		const FMaterialParameterInfo& Info)
	{
		const auto Result = MakeShared<FJsonObject>();
		Result->SetStringField(TEXT("name"), Info.Name.ToString());
		Result->SetStringField(TEXT("kind"), Kind.Name);
		Result->SetStringField(TEXT("association"), AssociationName(Info.Association));
		if (Info.Index != INDEX_NONE) Result->SetNumberField(TEXT("index"), Info.Index);
		const FHashedMaterialParameterInfo Parameter(Info);
		FMaterialParameterMetadata Value;
		const bool bOverridden = Instance.GetParameterOverrideValue(Kind.Type, Parameter, Value);
		Result->SetBoolField(TEXT("overridden"), bOverridden);
		if (bOverridden) Result->SetField(TEXT("value"), InstanceValueJson(Kind.Type, Value.Value));
		if (Instance.Parent && Instance.GetParameterValue(
			Kind.Type, Parameter, Value, EMaterialGetParameterValueFlags::CheckNonOverrides))
		{
			const auto Inherited = InstanceValueJson(Kind.Type, Value.Value);
			Result->SetField(TEXT("parentValue"), Inherited);
			if (!bOverridden) Result->SetField(TEXT("value"), Inherited);
		}
		return Result;
	}

	bool ResetInstanceValue(UMaterialInstanceConstant& Instance, EMaterialParameterType Kind, const FMaterialParameterInfo& Info)
	{
		const auto Matches = [&Info](const auto& Entry) { return Entry.ParameterInfo == Info; };
		switch (Kind)
		{
		case EMaterialParameterType::Scalar: return Instance.ScalarParameterValues.RemoveAll(Matches) > 0;
		case EMaterialParameterType::Vector: return Instance.VectorParameterValues.RemoveAll(Matches) > 0;
		case EMaterialParameterType::Texture: return Instance.TextureParameterValues.RemoveAll(Matches) > 0;
		case EMaterialParameterType::StaticSwitch:
			{
				auto Static = Instance.GetStaticParameters();
				const bool bChanged = Static.StaticSwitchParameters.RemoveAll(Matches) > 0;
				if (bChanged)
				{
					Instance.UpdateStaticPermutation(Static);
				}
				return bChanged;
			}
		default: return false;
		}
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleMaterialInstance(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Action = TEXT("inspect"), Name, KindName, Association;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path))
	{
		return MCPResponse::Error(TEXT("missing_path: provide a Material Instance path"));
	}
	auto* Instance = Cast<UMaterialInstanceConstant>(LoadMaterialInterface(Path));
	if (!Instance)
	{
		return MCPResponse::Error(TEXT("material_instance_not_found: ") + Path);
	}
	Params->TryGetStringField(TEXT("action"), Action);
	Params->TryGetStringField(TEXT("name"), Name);
	Params->TryGetStringField(TEXT("kind"), KindName);
	Params->TryGetStringField(TEXT("association"), Association);
	double Index = INDEX_NONE;
	const bool bHasIndex = Params->HasField(TEXT("index"));
	if (bHasIndex && (!Params->TryGetNumberField(TEXT("index"), Index) || !FMath::IsFinite(Index)
		|| Index < 0 || Index > MAX_int32 || Index != FMath::FloorToDouble(Index)))
	{
		return MCPResponse::Error(TEXT("invalid_parameter_index: use a nonnegative layer index"));
	}
	const auto Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("path"), Instance->GetPathName());
	Result->SetStringField(TEXT("parent"), GetPathNameSafe(Instance->Parent));
	if (Action == TEXT("parent"))
	{
		FString ParentPath;
		Params->TryGetStringField(TEXT("parent"), ParentPath);
		auto* Parent = ParentPath.IsEmpty() ? nullptr : LoadMaterialInterface(ParentPath);
		const auto* ParentInstance = Cast<UMaterialInstance>(Parent);
		if (!Parent || Parent == Instance || (ParentInstance && ParentInstance->IsChildOf(Instance)))
		{
			return MCPResponse::Error(TEXT("invalid_material_parent: choose a material outside this instance's descendants"));
		}
		if (!GEditor || GEditor->PlayWorld || !GEditor->CanTransact())
		{
			return MCPResponse::Error(TEXT("material_not_editable: finish PIE before reparenting"));
		}
		const bool bChanged = Instance->Parent != Parent;
		if (bChanged)
		{
			const FScopedTransaction Transaction(NSLOCTEXT("K2Workbench", "MaterialInstanceParent", "MCP: Change Material Instance Parent"));
			Instance->Modify();
			Instance->SetParentEditorOnly(Parent);
			UMaterialEditingLibrary::UpdateMaterialInstance(Instance);
		}
		Result->SetStringField(TEXT("parent"), Parent->GetPathName());
		Result->SetBoolField(TEXT("changed"), bChanged);
		return MCPResponse::Ok(Result);
	}

	const bool bInspect = Action == TEXT("inspect");
	const bool bReset = Action == TEXT("reset");
	if (!bInspect && !bReset && Action != TEXT("set"))
	{
		return MCPResponse::Error(TEXT("invalid_action: use inspect, set, reset or parent"));
	}
	if (!bInspect && (Name.IsEmpty() || KindName.IsEmpty()))
	{
		return MCPResponse::Error(TEXT("missing_parameter: set and reset need a name and a kind"));
	}
	TArray<TSharedPtr<FJsonValue>> Entries;
	const FInstanceKind* MatchKind = nullptr;
	FMaterialParameterInfo Match;
	int32 Matches = 0;
	for (const auto& Kind : Kinds)
	{
		if (!KindName.IsEmpty() && KindName != Kind.Name) continue;
		TArray<FMaterialParameterInfo> Parameters;
		TArray<FGuid> Guids;
		(Instance->*Kind.GetNames)(Parameters, Guids);
		for (const auto& Info : Parameters)
		{
			if ((!Name.IsEmpty() && Info.Name != FName(*Name))
				|| (!Association.IsEmpty() && Association != AssociationName(Info.Association))
				|| (bHasIndex && Info.Index != Index))
			{
				continue;
			}
			if (bInspect)
			{
				Entries.Add(MakeShared<FJsonValueObject>(DescribeInstanceValue(*Instance, Kind, Info)));
			}
			else
			{
				MatchKind = &Kind;
				Match = Info;
				++Matches;
			}
		}
	}
	if (bInspect)
	{
		Result->SetArrayField(TEXT("parameters"), MoveTemp(Entries));
		return MCPResponse::Ok(Result);
	}
	if (Matches != 1)
	{
		return MCPResponse::Error(Matches == 0 ? TEXT("material_parameter_not_found")
			: TEXT("ambiguous_material_parameter: provide the association and index from inspect"));
	}
	if (!GEditor || GEditor->PlayWorld || !GEditor->CanTransact())
	{
		return MCPResponse::Error(TEXT("material_not_editable: finish PIE before editing an instance"));
	}

	FMaterialParameterMetadata Previous;
	if (bReset && !Instance->GetParameterOverrideValue(MatchKind->Type, FHashedMaterialParameterInfo(Match), Previous))
	{
		Result->SetBoolField(TEXT("changed"), false);
		Result->SetObjectField(TEXT("parameter"), DescribeInstanceValue(*Instance, *MatchKind, Match));
		return MCPResponse::Ok(Result);
	}
	const auto Value = Params->TryGetField(TEXT("value"));
	double Scalar = 0;
	bool bSwitch = false;
	FLinearColor Color = FLinearColor::White;
	UTexture* Texture = nullptr;
	bool bValid = bReset;
	if (Value && !bReset)
	{
		switch (MatchKind->Type)
		{
		case EMaterialParameterType::Scalar:
			bValid = Value->TryGetNumber(Scalar) && FMath::IsFinite(Scalar) && FMath::Abs(Scalar) <= MAX_flt;
			break;
		case EMaterialParameterType::Vector:
			{
				const TSharedPtr<FJsonObject>* Object = nullptr;
				double R = 0, G = 0, B = 0, A = 1;
				bValid = Value->TryGetObject(Object) && (*Object)->TryGetNumberField(TEXT("r"), R)
					&& (*Object)->TryGetNumberField(TEXT("g"), G) && (*Object)->TryGetNumberField(TEXT("b"), B)
					&& (!(*Object)->HasField(TEXT("a")) || (*Object)->TryGetNumberField(TEXT("a"), A))
					&& FMath::IsFinite(R) && FMath::IsFinite(G) && FMath::IsFinite(B) && FMath::IsFinite(A)
					&& FMath::Abs(R) <= MAX_flt && FMath::Abs(G) <= MAX_flt && FMath::Abs(B) <= MAX_flt && FMath::Abs(A) <= MAX_flt;
				if (bValid) Color = FLinearColor(R, G, B, A);
				break;
			}
		case EMaterialParameterType::Texture:
			{
				FString TexturePath;
				bValid = Value->TryGetString(TexturePath) && !TexturePath.IsEmpty();
				if (bValid) Texture = LoadObject<UTexture>(nullptr, *TexturePath);
				bValid = Texture != nullptr;
				break;
			}
		case EMaterialParameterType::StaticSwitch:
			bValid = Value->TryGetBool(bSwitch);
			break;
		default: break;
		}
	}
	if (!bValid)
	{
		return MCPResponse::Error(TEXT("invalid_material_parameter_value: provide a value matching the parameter kind"));
	}

	const FScopedTransaction Transaction(NSLOCTEXT("K2Workbench", "MaterialInstanceEdit", "MCP: Edit Material Instance"));
	Instance->Modify();
	if (auto* Data = Instance->GetEditorOnlyData()) Data->Modify();
	if (bReset)
	{
		if (!ResetInstanceValue(*Instance, MatchKind->Type, Match))
		{
			return MCPResponse::Error(TEXT("material_parameter_reset_failed"));
		}
	}
	else
	{
		switch (MatchKind->Type)
		{
		case EMaterialParameterType::Scalar: Instance->SetScalarParameterValueEditorOnly(Match, Scalar); break;
		case EMaterialParameterType::Vector: Instance->SetVectorParameterValueEditorOnly(Match, Color); break;
		case EMaterialParameterType::Texture: Instance->SetTextureParameterValueEditorOnly(Match, Texture); break;
		case EMaterialParameterType::StaticSwitch: Instance->SetStaticSwitchParameterValueEditorOnly(Match, bSwitch); break;
		default: checkNoEntry(); break;
		}
	}
	UMaterialEditingLibrary::UpdateMaterialInstance(Instance);
	const auto Updated = DescribeInstanceValue(*Instance, *MatchKind, Match);
	if (Updated->GetBoolField(TEXT("overridden")) == bReset)
	{
		return MCPResponse::Error(TEXT("material_parameter_update_not_verified"));
	}
	Result->SetBoolField(TEXT("changed"), true);
	Result->SetObjectField(TEXT("parameter"), Updated);
	return MCPResponse::Ok(Result);
}
