// Copyright Epic Games, Inc. All Rights Reserved.

/**
 * Authoring material graphs, which nothing here could do.
 *
 * `create_material` makes a material with a few fixed expressions - a colour parameter, a roughness
 * scalar, an optional texture sample - and that is the whole surface. Anything a material is actually
 * FOR is out of reach: a Panner, a TexCoord, Time, a Sine, a mask into opacity. Asked for floor
 * arrows that scroll toward a target - one of the most ordinary effects in a game - the honest answer
 * was that this tool cannot make that material, and the workaround was a flat ribbon.
 *
 * That is a hole in the claim that this supports what a person has in the editor, and it is a wide
 * one: masked foliage, panning water, blinking indicators, dissolves, UV animation of any kind.
 *
 * ## The shape
 *
 * One call, mirroring `build_graph` on the Blueprint side, because the alternative is a call per node
 * plus a call per wire and a caller that has to keep the ids straight. Refs are local to the call:
 *
 *   nodes:       [{ ref, type, x, y, properties }]
 *   connections: [{ from, fromOutput, to, toInput }]
 *   outputs:     [{ from, fromOutput, property }]
 *   settings:    { blendMode, shadingModel, twoSided }
 *
 * `type` is the expression class without its prefix - "Panner" finds UMaterialExpressionPanner. The
 * class is resolved by name rather than switched on, so every expression the engine has is reachable
 * the day it exists, and a typo is answered with what was actually looked for.
 *
 * ## Settings are not an afterthought
 *
 * `blendMode` and `shadingModel` are here because the graph alone is not the effect. Chevrons with an
 * alpha mask render as an opaque rectangle until the blend mode is Masked, and a floor marker reads
 * as mud until the shading model is Unlit. Both are one property on the material and both are
 * invisible in the graph, which is exactly the kind of thing a caller forgets and then cannot see.
 */

#include "MCPCommandHandler.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunction.h"
#include "ScopedTransaction.h"
#include "DiffUtils.h"
#include "Editor.h"
#include "IMaterialEditor.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Editor/Transactor.h"
#include "HAL/FileManager.h"
#include "MaterialGraph/MaterialGraph.h"
#include "MaterialShared.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "RHI.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

#include "MCPResponse.h"

namespace
{
/** Return an editor diagnostic through the shared MCP envelope. */
TSharedRef<FJsonObject> Refuse(const FString& Code, const FString& Detail)
{
	return MCPResponse::Fail(MakeShared<FJsonObject>(), Code, Detail);
}

/** Stand-in for an absent array, so callers can bind a reference without testing for null first. */
const TArray<TSharedPtr<FJsonValue>> EmptyJsonArray;

/**
 * Accept the word a person says, not the engine's identifier.
 *
 * "Masked" is what the editor's own dropdown shows and what anyone would type; `BLEND_Masked` is the
 * enum. Demanding the latter makes the caller guess a prefix, and the first attempt at this command
 * failed on exactly that - after it had already created ten expressions.
 *
 * The engine spelling is still accepted, so nothing that worked stops working.
 */
struct FEnumAlias
{
	const TCHAR* Friendly;
	const TCHAR* Engine;
};

const FEnumAlias BlendModeAliases[] = {
	{ TEXT("Opaque"), TEXT("BLEND_Opaque") },
	{ TEXT("Masked"), TEXT("BLEND_Masked") },
	{ TEXT("Translucent"), TEXT("BLEND_Translucent") },
	{ TEXT("Additive"), TEXT("BLEND_Additive") },
	{ TEXT("Modulate"), TEXT("BLEND_Modulate") },
	{ TEXT("AlphaComposite"), TEXT("BLEND_AlphaComposite") },
	{ TEXT("AlphaHoldout"), TEXT("BLEND_AlphaHoldout") },
};

const FEnumAlias ShadingModelAliases[] = {
	{ TEXT("Unlit"), TEXT("MSM_Unlit") },
	{ TEXT("DefaultLit"), TEXT("MSM_DefaultLit") },
	{ TEXT("Subsurface"), TEXT("MSM_Subsurface") },
	{ TEXT("PreintegratedSkin"), TEXT("MSM_PreintegratedSkin") },
	{ TEXT("ClearCoat"), TEXT("MSM_ClearCoat") },
	{ TEXT("SubsurfaceProfile"), TEXT("MSM_SubsurfaceProfile") },
	{ TEXT("TwoSidedFoliage"), TEXT("MSM_TwoSidedFoliage") },
	{ TEXT("Hair"), TEXT("MSM_Hair") },
	{ TEXT("Cloth"), TEXT("MSM_Cloth") },
	{ TEXT("Eye"), TEXT("MSM_Eye") },
	{ TEXT("SingleLayerWater"), TEXT("MSM_SingleLayerWater") },
};

/** Resolve a setting to its engine spelling, or list what was allowed. Nothing is written here. */
template <int32 N>
bool ResolveEnumSetting(const FEnumAlias (&Aliases)[N], const FString& Given, const TCHAR* What,
	FString& OutValue, FString& OutError)
{
	for (const FEnumAlias& Alias : Aliases)
	{
		if (Given.Equals(Alias.Friendly, ESearchCase::IgnoreCase) || Given.Equals(Alias.Engine, ESearchCase::IgnoreCase))
		{
			OutValue = Alias.Engine;
			return true;
		}
	}
	TArray<FString> Allowed;
	for (const FEnumAlias& Alias : Aliases)
	{
		Allowed.Add(Alias.Friendly);
	}
	OutError = FString::Printf(TEXT("'%s' is not a %s. These are: %s. Nothing was changed."),
		*Given, What, *FString::Join(Allowed, TEXT(", ")));
	return false;
}

/** `nodes`, `connections` and `outputs` are all optional; absent reads as empty, never as an error. */
const TArray<TSharedPtr<FJsonValue>>& ArrayFieldOrEmpty(const TSharedPtr<FJsonObject>& Params, const TCHAR* Field)
{
	const TArray<TSharedPtr<FJsonValue>>* Found = nullptr;
	return Params->TryGetArrayField(Field, Found) && Found ? *Found : EmptyJsonArray;
}

/** Every material output this understands, spelled as the editor spells it. */
struct FMaterialOutputTarget
{
	const TCHAR* Name;
	EMaterialProperty Property;
};

const FMaterialOutputTarget MaterialOutputs[] = {
	{ TEXT("BaseColor"), MP_BaseColor },
	{ TEXT("Metallic"), MP_Metallic },
	{ TEXT("Specular"), MP_Specular },
	{ TEXT("Roughness"), MP_Roughness },
	{ TEXT("EmissiveColor"), MP_EmissiveColor },
	{ TEXT("Opacity"), MP_Opacity },
	{ TEXT("OpacityMask"), MP_OpacityMask },
	{ TEXT("Normal"), MP_Normal },
	{ TEXT("WorldPositionOffset"), MP_WorldPositionOffset },
	{ TEXT("AmbientOcclusion"), MP_AmbientOcclusion },
};

/**
 * Find a material expression class from the short name a person would say.
 *
 * Resolved by name instead of a switch so the whole expression library is reachable, including
 * whatever the next engine version adds. Tries the plain name first, then the Parameter variants,
 * because "TextureSample" and "TextureSampleParameter2D" are both things callers reasonably type.
 */
UClass* FindExpressionClass(const FString& TypeName)
{
	const FString Trimmed = TypeName.TrimStartAndEnd();
	if (Trimmed.IsEmpty())
	{
		return nullptr;
	}

	// Accept both "Panner" and "MaterialExpressionPanner".
	FString Bare = Trimmed;
	Bare.RemoveFromStart(TEXT("MaterialExpression"));

	const FString Candidates[] = {
		FString::Printf(TEXT("/Script/Engine.MaterialExpression%s"), *Bare),
		FString::Printf(TEXT("/Script/Engine.MaterialExpression%sParameter"), *Bare),
	};

	for (const FString& Path : Candidates)
	{
		if (UClass* Found = FindObject<UClass>(nullptr, *Path))
		{
			if (Found->IsChildOf(UMaterialExpression::StaticClass()))
			{
				return Found;
			}
		}
	}
	return nullptr;
}

/** Expression type names that exist, for a "did you mean" that is derived rather than typed out. */
TArray<FString> SimilarExpressionTypes(const FString& TypeName)
{
	FString Bare = TypeName.TrimStartAndEnd();
	Bare.RemoveFromStart(TEXT("MaterialExpression"));
	const FString Lower = Bare.ToLower();

	TArray<FString> Similar;
	for (TObjectIterator<UClass> It; It; ++It)
	{
		UClass* Class = *It;
		if (!Class->IsChildOf(UMaterialExpression::StaticClass()) || Class->HasAnyClassFlags(CLASS_Abstract))
		{
			continue;
		}
		FString Name = Class->GetName();
		Name.RemoveFromStart(TEXT("MaterialExpression"));
		// Substring either way: a caller who typed too much ("PannerNode") and one who typed too
		// little ("Pan") are both looking for Panner.
		if (Name.ToLower().Contains(Lower) || (Lower.Len() >= 3 && Lower.Contains(Name.ToLower())))
		{
			Similar.Add(Name);
			if (Similar.Num() >= 8)
			{
				break;
			}
		}
	}
	Similar.Sort();
	return Similar;
}

/**
 * Set one property by name, reporting what actually went wrong.
 *
 * Takes a UObject rather than an expression because the material itself needs the same treatment -
 * BlendMode and ShadingModel are ordinary reflected properties, and duplicating this for them would
 * mean two places to get the silent-None guard wrong.
 */
bool SetPropertyByName(UObject* Target, const FString& Name, const FString& Value, FString& OutError)
{
	FProperty* Property = Target->GetClass()->FindPropertyByName(FName(*Name));
	if (!Property)
	{
		TArray<FString> Names;
		for (TFieldIterator<FProperty> It(Target->GetClass()); It; ++It)
		{
			Names.Add(It->GetName());
		}
		Names.Sort();
		OutError = FString::Printf(TEXT("no property '%s' on %s (it has: %s)"),
			*Name, *Target->GetClass()->GetName(),
			*FString::Join(Names, TEXT(", ")));
		return false;
	}

	Target->Modify();
	void* ValuePtr = Property->ContainerPtrToValuePtr<void>(Target);

	// Same silent-None guard as set_asset_property: ImportText on an object property with an
	// unresolvable path "succeeds" by writing null, which reads back as a call that set nothing.
	const FObjectPropertyBase* ObjectProperty = CastField<FObjectPropertyBase>(Property);
	if (!Property->ImportText_Direct(*Value, ValuePtr, Target, PPF_None))
	{
		OutError = FString::Printf(TEXT("could not parse '%s' as %s for '%s'"),
			*Value, *Property->GetCPPType(), *Name);
		return false;
	}
	if (ObjectProperty && !Value.Equals(TEXT("None"), ESearchCase::IgnoreCase))
	{
		if (ObjectProperty->GetObjectPropertyValue(ValuePtr) == nullptr)
		{
			OutError = FString::Printf(TEXT("'%s' did not resolve to an asset for '%s' - it was left unset rather than silently None"),
				*Value, *Name);
			return false;
		}
	}
	return true;
}

} // namespace

namespace
{
	bool WouldCreateMaterialCycle(UMaterialExpression& Source, const UMaterialExpression& Destination)
	{
		TSet<UMaterialExpression*> Visited;
		TArray<UMaterialExpression*> Pending{ &Source };
		while (!Pending.IsEmpty())
		{
			auto* Expression = Pending.Pop(EAllowShrinking::No);
			if (Expression == &Destination) return true;
			if (Visited.Contains(Expression)) continue;
			Visited.Add(Expression);
			for (FExpressionInputIterator Input{Expression}; Input; ++Input)
			{
				if (Input->Expression) Pending.Add(Input->Expression);
			}
		}
		return false;
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleBuildMaterialGraph(const TSharedPtr<FJsonObject>& Params)
{
	FString Path;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path))
	{
		return Refuse(TEXT("missing_path"),
			TEXT("build_material_graph needs `path`, the material to author, e.g. /Game/UI/M_Arrow."));
	}

	UMaterial* Material = LoadObject<UMaterial>(nullptr, *Path);
	if (!Material)
	{
		// A package path without the object name is the common shape, so try it before failing.
		FString Retry = Path;
		int32 Slash = INDEX_NONE;
		if (Retry.FindLastChar('/', Slash))
		{
			Retry = FString::Printf(TEXT("%s.%s"), *Path, *Path.Mid(Slash + 1));
			Material = LoadObject<UMaterial>(nullptr, *Retry);
		}
	}
	if (!Material)
	{
		return Refuse(TEXT("material_not_found"),
			FString::Printf(TEXT("No Material at %s. create_material makes one; this authors its graph. A MaterialInstance cannot be authored this way - instances only override parameters their parent declares."), *Path));
	}

	// --- validate settings BEFORE touching anything ------------------------------------------
	//
	// The first version applied these last, and the first real call proved why that is wrong: it
	// created ten expressions and then refused on a blend-mode spelling, leaving the material in a
	// state the caller could not see and could not safely retry - re-running would have duplicated
	// every parameter. Anything that can be checked without writing is checked here, so a refusal
	// means nothing happened.
	FString ResolvedBlendMode;
	FString ResolvedShadingModel;
	bool bHasTwoSided = false;
	bool bWantTwoSided = false;

	const TSharedPtr<FJsonObject>* Settings = nullptr;
	if (Params->TryGetObjectField(TEXT("settings"), Settings) && Settings)
	{
		FString Given, Error;
		if ((*Settings)->TryGetStringField(TEXT("blendMode"), Given)
			&& !ResolveEnumSetting(BlendModeAliases, Given, TEXT("blend mode"), ResolvedBlendMode, Error))
		{
			return Refuse(TEXT("bad_blend_mode"), Error);
		}
		if ((*Settings)->TryGetStringField(TEXT("shadingModel"), Given)
			&& !ResolveEnumSetting(ShadingModelAliases, Given, TEXT("shading model"), ResolvedShadingModel, Error))
		{
			return Refuse(TEXT("bad_shading_model"), Error);
		}
		bHasTwoSided = (*Settings)->TryGetBoolField(TEXT("twoSided"), bWantTwoSided);
	}

	// One transaction for the whole graph, so a person can Ctrl+Z the lot rather than undoing ten
	// expressions one at a time. Opened only after validation, so a refusal leaves no empty entry on
	// the undo stack.
	const bool bOwnsTransaction = !GEditor->IsTransactionActive();
	FScopedTransaction Transaction(NSLOCTEXT("K2Workbench", "MCPBuildMaterialGraph", "MCP: Build Material Graph"));
	const bool bWasDirty = Material->GetOutermost()->IsDirty();
	Material->Modify();
	if (auto* Data = Material->GetEditorOnlyData())
	{
		Data->Modify();
	}
	TMap<FExpressionInput*, FExpressionInput> PreviousOutputs;
	TMap<FString, FString> PreviousSettings;
	TArray<UMaterialExpression*> Added;
	bool bCompleted = false;
	ON_SCOPE_EXIT
	{
		if (!bCompleted)
		{
			for (UMaterialExpression* Expression : Added)
			{
				UMaterialEditingLibrary::DeleteMaterialExpression(Material, Expression);
			}
			for (const auto& Entry : PreviousOutputs)
			{
				*Entry.Key = Entry.Value;
			}
			for (const auto& Entry : PreviousSettings)
			{
				FString Ignored;
				SetPropertyByName(Material, Entry.Key, Entry.Value, Ignored);
			}
			if (bOwnsTransaction) Transaction.Cancel();
			Material->GetOutermost()->SetDirtyFlag(bWasDirty);
		}
	};

	// --- expressions -----------------------------------------------------------------------
	TMap<FString, UMaterialExpression*> ByRef;
	for (const TSharedPtr<FJsonValue>& Entry : ArrayFieldOrEmpty(Params, TEXT("nodes")))
	{
		const TSharedPtr<FJsonObject>* Node = nullptr;
		if (!Entry.IsValid() || !Entry->TryGetObject(Node) || !Node)
		{
			continue;
		}

		FString Ref, Type;
		(*Node)->TryGetStringField(TEXT("ref"), Ref);
		(*Node)->TryGetStringField(TEXT("type"), Type);
		if (Ref.IsEmpty() || Type.IsEmpty())
		{
			return Refuse(TEXT("bad_node"),
				TEXT("Every node needs `ref` (your own name for it) and `type` (the expression, e.g. \"Panner\"). Nothing was changed."));
		}
		if (ByRef.Contains(Ref))
		{
			return Refuse(TEXT("duplicate_ref"),
				FString::Printf(TEXT("Two nodes both use ref '%s'; refs address the wires, so they must be unique. Nothing was changed."), *Ref));
		}

		UClass* Class = FindExpressionClass(Type);
		if (!Class)
		{
			const TArray<FString> Similar = SimilarExpressionTypes(Type);
			return Refuse(TEXT("unknown_expression"),
				FString::Printf(TEXT("No material expression called '%s'.%s Nothing was changed."),
					*Type,
					Similar.Num() > 0
						? *FString::Printf(TEXT(" Did you mean: %s?"), *FString::Join(Similar, TEXT(", ")))
						: TEXT(" Names are the class without its MaterialExpression prefix, e.g. Panner, TextureCoordinate, Multiply, Time.")));
		}

		double X = 0.0, Y = 0.0;
		(*Node)->TryGetNumberField(TEXT("x"), X);
		(*Node)->TryGetNumberField(TEXT("y"), Y);

		UMaterialExpression* Expression = UMaterialEditingLibrary::CreateMaterialExpression(
			Material, Class, static_cast<int32>(X), static_cast<int32>(Y));
		if (!Expression)
		{
			return Refuse(TEXT("expression_not_created"),
				FString::Printf(TEXT("The engine refused to create a %s in this material."), *Type));
		}

		Added.Add(Expression);
		const TSharedPtr<FJsonObject>* Properties = nullptr;
		if ((*Node)->TryGetObjectField(TEXT("properties"), Properties) && Properties)
		{
			for (const auto& Pair : (*Properties)->Values)
			{
				FString AsString;
				if (!Pair.Value.IsValid() || !Pair.Value->TryGetString(AsString))
				{
					// Numbers and bools arrive as themselves; ImportText wants text either way.
					double AsNumber = 0.0;
					bool AsBool = false;
					if (Pair.Value.IsValid() && Pair.Value->TryGetNumber(AsNumber))
					{
						AsString = FString::SanitizeFloat(AsNumber);
					}
					else if (Pair.Value.IsValid() && Pair.Value->TryGetBool(AsBool))
					{
						AsString = AsBool ? TEXT("true") : TEXT("false");
					}
				}
				FString Error;
				// FString(...) around the key for the same reason as the settings below: 5.8 will not
				// implicitly convert the map's key type to const FString&, and 5.6 will.
				if (!SetPropertyByName(Expression, FString(Pair.Key), AsString, Error))
				{
					return Refuse(TEXT("property_not_set"),
						FString::Printf(TEXT("On node '%s' (%s): %s"), *Ref, *Type, *Error));
				}
			}
		}

		ByRef.Add(Ref, Expression);
	}

	// --- wires between expressions ---------------------------------------------------------
	int32 ConnectionsMade = 0;
	for (const TSharedPtr<FJsonValue>& Entry : ArrayFieldOrEmpty(Params, TEXT("connections")))
	{
		const TSharedPtr<FJsonObject>* Link = nullptr;
		if (!Entry.IsValid() || !Entry->TryGetObject(Link) || !Link)
		{
			continue;
		}
		FString From, To, FromOutput, ToInput;
		(*Link)->TryGetStringField(TEXT("from"), From);
		(*Link)->TryGetStringField(TEXT("to"), To);
		(*Link)->TryGetStringField(TEXT("fromOutput"), FromOutput);
		(*Link)->TryGetStringField(TEXT("toInput"), ToInput);

		UMaterialExpression** Source = ByRef.Find(From);
		UMaterialExpression** Dest = ByRef.Find(To);
		if (!Source || !Dest)
		{
			TArray<FString> Known;
			ByRef.GenerateKeyArray(Known);
			return Refuse(TEXT("unknown_ref"),
				FString::Printf(TEXT("Connection %s -> %s names a ref that is not in this call. Known refs: %s."),
					*From, *To, *FString::Join(Known, TEXT(", "))));
		}

		if (WouldCreateMaterialCycle(**Source, **Dest)
			|| !UMaterialEditingLibrary::ConnectMaterialExpressions(*Source, FromOutput, *Dest, ToInput))
		{
			return Refuse(TEXT("connection_refused"),
				FString::Printf(TEXT("The engine refused %s%s -> %s%s. Check the input name against the node in the editor - an empty name means the first pin."),
					*From, FromOutput.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(".%s"), *FromOutput),
					*To, ToInput.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(".%s"), *ToInput)));
		}
		++ConnectionsMade;
	}

	// --- wires into the material's own outputs ---------------------------------------------
	int32 OutputsMade = 0;
	for (const TSharedPtr<FJsonValue>& Entry : ArrayFieldOrEmpty(Params, TEXT("outputs")))
	{
		const TSharedPtr<FJsonObject>* Out = nullptr;
		if (!Entry.IsValid() || !Entry->TryGetObject(Out) || !Out)
		{
			continue;
		}
		FString From, FromOutput, PropertyName;
		(*Out)->TryGetStringField(TEXT("from"), From);
		(*Out)->TryGetStringField(TEXT("fromOutput"), FromOutput);
		(*Out)->TryGetStringField(TEXT("property"), PropertyName);

		UMaterialExpression** Source = ByRef.Find(From);
		if (!Source)
		{
			return Refuse(TEXT("unknown_ref"),
				FString::Printf(TEXT("Output names ref '%s', which is not in this call."), *From));
		}

		const FMaterialOutputTarget* Target = nullptr;
		for (const FMaterialOutputTarget& Candidate : MaterialOutputs)
		{
			if (PropertyName.Equals(Candidate.Name, ESearchCase::IgnoreCase))
			{
				Target = &Candidate;
				break;
			}
		}
		if (!Target)
		{
			TArray<FString> Names;
			for (const FMaterialOutputTarget& Candidate : MaterialOutputs)
			{
				Names.Add(Candidate.Name);
			}
			return Refuse(TEXT("unknown_output"),
				FString::Printf(TEXT("'%s' is not a material output. These are: %s."),
					*PropertyName, *FString::Join(Names, TEXT(", "))));
		}

		if (auto* Input = Material->GetExpressionInputForProperty(Target->Property))
		{
			if (!PreviousOutputs.Contains(Input))
			{
				PreviousOutputs.Add(Input, *Input);
			}
		}
		if (!UMaterialEditingLibrary::ConnectMaterialProperty(*Source, FromOutput, Target->Property))
		{
			return Refuse(TEXT("output_refused"),
				FString::Printf(TEXT("The engine refused %s -> %s."), *From, *PropertyName));
		}
		++OutputsMade;
	}

	// --- material settings ------------------------------------------------------------------
	//
	// The graph alone is not the effect: an alpha mask renders as an opaque rectangle until the blend
	// mode is Masked, and a floor marker reads as mud until it is Unlit. Both are invisible in the
	// graph, so they are set here rather than left for the caller to discover.
	// Validated at the top of the call, before a single expression was created. Applying them here is
	// now only assignment - it cannot fail, so it cannot leave a half-built graph behind.
	TArray<FString> SettingsApplied;
	auto RememberSetting = [&](const TCHAR* Name)
	{
		if (const auto* Property = Material->GetClass()->FindPropertyByName(FName(Name)))
		{
			FString Value;
			Property->ExportText_InContainer(0, Value, Material, nullptr, Material, PPF_None);
			PreviousSettings.Add(Name, MoveTemp(Value));
		}
	};
	if (!ResolvedBlendMode.IsEmpty())
	{
		RememberSetting(TEXT("BlendMode"));
		FString Error;
		// FString(TEXT(...)) rather than TEXT(...): 5.8 will not implicitly convert the literal to
		// const FString&, and 5.6 will, so the bare form compiles on one engine and not the other.
		if (!SetPropertyByName(Material, FString(TEXT("BlendMode")), ResolvedBlendMode, Error))
		{
			return Refuse(TEXT("bad_blend_mode"), Error);
		}
		SettingsApplied.Add(FString::Printf(TEXT("BlendMode=%s"), *ResolvedBlendMode));
	}
	if (!ResolvedShadingModel.IsEmpty())
	{
		RememberSetting(TEXT("ShadingModel"));
		FString Error;
		if (!SetPropertyByName(Material, FString(TEXT("ShadingModel")), ResolvedShadingModel, Error))
		{
			return Refuse(TEXT("bad_shading_model"), Error);
		}
		SettingsApplied.Add(FString::Printf(TEXT("ShadingModel=%s"), *ResolvedShadingModel));
	}
	if (bHasTwoSided)
	{
		RememberSetting(TEXT("TwoSided"));
		Material->TwoSided = bWantTwoSided ? 1 : 0;
		SettingsApplied.Add(FString::Printf(TEXT("TwoSided=%s"), bWantTwoSided ? TEXT("true") : TEXT("false")));
	}

	UMaterialEditingLibrary::RecompileMaterial(Material);
	Material->MarkPackageDirty();
	bCompleted = true;

	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("next"),
		TEXT("save_asset to keep it. Parameters you added are settable at runtime with set_material_parameter or a dynamic material instance."));
	Result->SetNumberField(TEXT("expressionsAdded"), ByRef.Num());
	Result->SetNumberField(TEXT("connectionsMade"), ConnectionsMade);
	Result->SetNumberField(TEXT("outputsConnected"), OutputsMade);
	if (SettingsApplied.Num() > 0)
	{
		Result->SetStringField(TEXT("settings"), FString::Join(SettingsApplied, TEXT(", ")));
	}
	Result->SetStringField(TEXT("material"), Material->GetPathName());
	return MCPResponse::Ok(Result);
}

namespace
{
	template <typename AssetType = UObject>
	AssetType* LoadGraphAsset(FString Path)
	{
		if (!Path.Contains(TEXT(".")))
		{
			Path += TEXT(".") + FPackageName::GetShortName(Path);
		}
		return LoadObject<AssetType>(nullptr, *Path);
	}

	IMaterialEditor* FindOpenMaterialEditor(UObject& Asset)
	{
		auto* Subsystem = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr;
		auto* Instance = Subsystem ? Subsystem->FindEditorForAsset(&Asset, false) : nullptr;
		return Instance && Instance->GetEditorName() == TEXT("MaterialEditor")
			? static_cast<IMaterialEditor*>(Instance) : nullptr;
	}

	struct FMaterialGraphTarget
	{
		UMaterial* Material;
		UMaterialFunction* Function;
		UMaterial* EditorMaterial;

		explicit FMaterialGraphTarget(UObject& Asset, UMaterial* Preview = nullptr)
			: Material(Cast<UMaterial>(&Asset)), Function(Cast<UMaterialFunction>(&Asset)), EditorMaterial(Preview)
		{
			if (Material && Preview)
			{
				Material = Preview;
			}
			else if (Function && Preview && Preview->MaterialGraph && Preview->MaterialGraph->MaterialFunction)
			{
				Function = Preview->MaterialGraph->MaterialFunction;
			}
			else if (Function)
			{
				EditorMaterial = nullptr;
			}
		}

		UObject& Owner() const { return Function ? static_cast<UObject&>(*Function) : *Material; }
		UMaterial* ExpressionMaterial() const { return Material ? Material : EditorMaterial; }

		FMaterialExpressionCollection& Expressions() const
		{
			if (auto* InMaterial = ExpressionMaterial()) return InMaterial->GetExpressionCollection();
			return Function->GetExpressionCollection();
		}

		TConstArrayView<TObjectPtr<UMaterialExpression>> Nodes() const
		{
			if (auto* InMaterial = ExpressionMaterial()) return InMaterial->GetExpressions();
			return Function->GetExpressions();
		}

		UMaterialGraph* Graph() const
		{
			if (auto* InMaterial = ExpressionMaterial()) return InMaterial->MaterialGraph;
			return Function->MaterialGraph;
		}

		FExpressionInput* RootInput(EMaterialProperty Property) const
		{
			return Material ? Material->GetExpressionInputForProperty(Property) : nullptr;
		}

		void Modify() const
		{
			Owner().Modify();
			if (Function) Function->GetEditorOnlyData()->Modify();
			if (auto* InMaterial = ExpressionMaterial())
			{
				if (InMaterial != Material) InMaterial->Modify();
				if (auto* Data = InMaterial->GetEditorOnlyData()) Data->Modify();
			}
			if (auto* InGraph = Graph()) InGraph->Modify();
		}
	};

	const TCHAR* MaterialGraphKind(const FMaterialGraphTarget& Target)
	{
		if (!Target.Function) return TEXT("material");
		switch (Target.Function->GetMaterialFunctionUsage())
		{
		case EMaterialFunctionUsage::MaterialLayer: return TEXT("layer");
		case EMaterialFunctionUsage::MaterialLayerBlend: return TEXT("blend");
		default: return TEXT("function");
		}
	}

	FString ExpressionId(UMaterialExpression& Expression)
	{
		const auto& Guid = Expression.GetMaterialExpressionId();
		return Guid.IsValid() ? Guid.ToString(EGuidFormats::Digits) : TEXT("name:") + Expression.GetName();
	}

	bool IsMaterialLinkProperty(const FProperty* Property)
	{
		const auto* Struct = CastField<FStructProperty>(Property);
		static const auto* Input = FindObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.ExpressionInput"));
		return (Struct && Input && Struct->Struct->IsChildOf(Input))
			|| Property->GetFName() == TEXT("DefaultLayers") || Property->GetFName() == TEXT("MaterialFunction");
	}

	TSharedRef<FJsonObject> MaterialProperties(UObject& Object)
	{
		const auto Result = MakeShared<FJsonObject>();
		for (TFieldIterator<FProperty> It(Object.GetClass()); It; ++It)
		{
			if (It->HasAnyPropertyFlags(CPF_Edit) && !It->HasAnyPropertyFlags(CPF_Transient | CPF_Deprecated))
			{
				if (IsMaterialLinkProperty(*It)) continue;
				FString Value;
				It->ExportText_InContainer(0, Value, &Object, nullptr, &Object, PPF_ExportsNotFullyQualified);
				Result->SetStringField(It->GetName(), Value);
			}
		}
		return Result;
	}

	TSharedRef<FJsonObject> MaterialInput(const FExpressionInput& Input)
	{
		const auto Result = MakeShared<FJsonObject>();
		if (Input.Expression)
		{
			Result->SetStringField(TEXT("from"), ExpressionId(*Input.Expression));
			Result->SetNumberField(TEXT("output"), Input.OutputIndex);
		}
		return Result;
	}

	FString MaterialOutputName(EMaterialProperty Property)
	{
		FString Name = StaticEnum<EMaterialProperty>()->GetNameStringByValue(Property);
		Name.RemoveFromStart(TEXT("MP_"));
		return Name;
	}

	FName MaterialInputName(const UMaterialExpression& Expression, int32 Index)
	{
		if (const auto* Call = Cast<UMaterialExpressionMaterialFunctionCall>(&Expression);
			Call && Call->FunctionInputs.IsValidIndex(Index))
		{
			return Call->FunctionInputs[Index].Input.InputName;
		}
		return Expression.GetInputName(Index);
	}

	void DescribeMaterialSignature(UObject& Expression, FJsonObject& Node)
	{
		if (const auto* Input = Cast<UMaterialExpressionFunctionInput>(&Expression))
		{
			Node.SetStringField(TEXT("port"), TEXT("input"));
			Node.SetStringField(TEXT("name"), Input->InputName.ToString());
			Node.SetStringField(TEXT("type"), StaticEnum<EFunctionInputType>()->GetNameStringByValue(Input->InputType));
			Node.SetNumberField(TEXT("sortPriority"), Input->SortPriority);
		}
		else if (const auto* Output = Cast<UMaterialExpressionFunctionOutput>(&Expression))
		{
			Node.SetStringField(TEXT("port"), TEXT("output"));
			Node.SetStringField(TEXT("name"), Output->OutputName.ToString());
			Node.SetNumberField(TEXT("sortPriority"), Output->SortPriority);
		}
		else if (const auto* Call = Cast<UMaterialExpressionMaterialFunctionCall>(&Expression); Call && Call->MaterialFunction)
		{
			Node.SetStringField(TEXT("function"), Call->MaterialFunction->GetPathName());
		}
	}

	TArray<TSharedPtr<FJsonValue>> DescribeMaterialLayers(const FMaterialLayersFunctions& Stack)
	{
		TArray<TSharedPtr<FJsonValue>> Layers;
		for (int32 Index = 0; Index < Stack.Layers.Num(); ++Index)
		{
			const auto Entry = MakeShared<FJsonObject>();
			Entry->SetNumberField(TEXT("index"), Index);
			Entry->SetStringField(TEXT("name"), Stack.GetLayerName(Index).ToString());
			if (Stack.Layers[Index]) Entry->SetStringField(TEXT("layer"), Stack.Layers[Index]->GetPathName());
			if (Stack.Blends.IsValidIndex(Index - 1) && Stack.Blends[Index - 1])
			{
				Entry->SetStringField(TEXT("blend"), Stack.Blends[Index - 1]->GetPathName());
			}
			if (Stack.EditorOnly.LayerGuids.IsValidIndex(Index))
			{
				Entry->SetStringField(TEXT("guid"), Stack.EditorOnly.LayerGuids[Index].ToString(EGuidFormats::Digits));
			}
			if (Stack.EditorOnly.LayerStates.IsValidIndex(Index))
			{
				Entry->SetBoolField(TEXT("visible"), Stack.GetLayerVisibility(Index));
			}
			Layers.Add(MakeShared<FJsonValueObject>(Entry));
		}
		return Layers;
	}

	TSharedRef<FJsonObject> CaptureMaterial(const FMaterialGraphTarget& Target, bool bProperties)
	{
		const auto Nodes = MakeShared<FJsonObject>();
		for (UMaterialExpression* Expression : Target.Nodes())
		{
			if (!Expression) continue;
			const auto Node = MakeShared<FJsonObject>();
			Node->SetStringField(TEXT("class"), Expression->GetClass()->GetName());
			TArray<FString> Caption;
			Expression->GetCaption(Caption);
			if (!Caption.IsEmpty()) Node->SetStringField(TEXT("title"), FString::Join(Caption, TEXT(" ")));
			Node->SetNumberField(TEXT("x"), Expression->MaterialExpressionEditorX);
			Node->SetNumberField(TEXT("y"), Expression->MaterialExpressionEditorY);
			if (Expression->SubgraphExpression)
			{
				Node->SetStringField(TEXT("subgraph"), ExpressionId(*Expression->SubgraphExpression));
			}

			TArray<TSharedPtr<FJsonValue>> InputList;
			for (int32 Index = 0; const FExpressionInput* Input = Expression->GetInput(Index); ++Index)
			{
				const auto Port = MaterialInput(*Input);
				Port->SetStringField(TEXT("name"), MaterialInputName(*Expression, Index).ToString());
				InputList.Add(MakeShared<FJsonValueObject>(Port));
			}
			Node->SetArrayField(TEXT("inputs"), MoveTemp(InputList));

			TArray<TSharedPtr<FJsonValue>> Outputs;
			for (const auto& Port : Expression->GetOutputs())
			{
				Outputs.Add(MakeShared<FJsonValueString>(Port.OutputName.ToString()));
			}
			Node->SetArrayField(TEXT("outputs"), MoveTemp(Outputs));
			DescribeMaterialSignature(*Expression, *Node);
			if (const auto* Layers = Cast<UMaterialExpressionMaterialAttributeLayers>(Expression))
			{
				Node->SetArrayField(TEXT("layers"), DescribeMaterialLayers(Layers->DefaultLayers));
			}
			if (bProperties) Node->SetObjectField(TEXT("properties"), MaterialProperties(*Expression));
			Nodes->SetObjectField(ExpressionId(*Expression), Node);
		}
		const auto Root = MakeShared<FJsonObject>();
		for (int32 Index = 0; Index < MP_MAX; ++Index)
		{
			const auto Property = static_cast<EMaterialProperty>(Index);
			if (const auto* Input = Target.RootInput(Property))
			{
				Root->SetObjectField(MaterialOutputName(Property), MaterialInput(*Input));
			}
		}
		const auto Result = MakeShared<FJsonObject>();
		Result->SetObjectField(TEXT("nodes"), Nodes);
		Result->SetObjectField(TEXT("root"), Root);
		Result->SetObjectField(TEXT("settings"), MaterialProperties(Target.Owner()));
		Result->SetStringField(TEXT("kind"), MaterialGraphKind(Target));
		return Result;
	}

	TSharedRef<FJsonObject> MaterialChanges(const FJsonObject& Before, const FJsonObject& After, int32 Depth)
	{
		TSet<FString> Names;
		for (const auto& Entry : Before.Values) Names.Add(FString(Entry.Key.Len(), *Entry.Key));
		for (const auto& Entry : After.Values) Names.Add(FString(Entry.Key.Len(), *Entry.Key));
		const auto Result = MakeShared<FJsonObject>();
		for (const FString& Name : Names)
		{
			const auto Old = Before.TryGetField(Name);
			const auto New = After.TryGetField(Name);
			if (Old && New && *Old == *New) continue;
			if (Depth > 0 && Old && New && Old->Type == EJson::Object && New->Type == EJson::Object)
			{
				Result->SetObjectField(Name, MaterialChanges(*Old->AsObject(), *New->AsObject(), Depth - 1));
			}
			else
			{
				const auto Detail = MakeShared<FJsonObject>();
				if (Old) Detail->SetField(TEXT("before"), Old);
				if (New) Detail->SetField(TEXT("after"), New);
				Result->SetObjectField(Name, Detail);
			}
		}
		return Result;
	}

	FExpressionInput* FindPatchInput(const FMaterialGraphTarget& Target, UMaterialExpression* Expression, const FJsonValue& Spec)
	{
		double Number = 0;
		if (Spec.TryGetNumber(Number) && FMath::IsFinite(Number) && Number >= 0
			&& Number <= MAX_int32 && Number == FMath::FloorToDouble(Number))
		{
			return Expression ? Expression->GetInput(static_cast<int32>(Number)) : nullptr;
		}
		FString Name;
		if (!Spec.TryGetString(Name)) return nullptr;
		if (Expression)
		{
			for (int32 Index = 0; auto* Input = Expression->GetInput(Index); ++Index)
			{
				if (MaterialInputName(*Expression, Index).ToString().Equals(Name, ESearchCase::IgnoreCase)
					|| Expression->GetInputName(Index).ToString().Equals(Name, ESearchCase::IgnoreCase)) return Input;
			}
			return nullptr;
		}
		for (int32 Index = 0; Index < MP_MAX; ++Index)
		{
			const auto Property = static_cast<EMaterialProperty>(Index);
			if (MaterialOutputName(Property).Equals(Name, ESearchCase::IgnoreCase))
			{
				return Target.RootInput(Property);
			}
		}
		return nullptr;
	}

	bool ApplyLayerStep(UMaterialExpressionMaterialAttributeLayers& Node, const FJsonObject& Step, FString& Error)
	{
		auto Stack = Node.DefaultLayers;
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 8
		if (!Stack.Tree.IsEmpty())
		{
			Error = TEXT("Use a flat Material Attribute Layers stack");
			return false;
		}
#endif
		if (Stack.IsEmpty()) Stack.AddDefaultBackgroundLayer();
		const int32 Count = Stack.Layers.Num();
		if (Stack.Blends.Num() != Count - 1 || Stack.EditorOnly.LayerStates.Num() != Count
			|| Stack.EditorOnly.LayerNames.Num() != Count || Stack.EditorOnly.LayerGuids.Num() != Count
			|| Stack.EditorOnly.LayerLinkStates.Num() != Count || Stack.EditorOnly.RestrictToLayerRelatives.Num() != Count
			|| Stack.EditorOnly.RestrictToBlendRelatives.Num() != Count - 1)
		{
			Error = TEXT("Material layer stack metadata is inconsistent");
			return false;
		}
		FString Action;
		Step.TryGetStringField(TEXT("action"), Action);
		int32 Index = INDEX_NONE;
		if (Action == TEXT("append"))
		{
			Index = Stack.AppendBlendedLayer();
		}
		else if (!Step.TryGetNumberField(TEXT("index"), Index) || !Stack.Layers.IsValidIndex(Index))
		{
			Error = TEXT("Layer index is out of range");
			return false;
		}
		if (Action == TEXT("remove") || Action == TEXT("move"))
		{
			int32 Destination = INDEX_NONE;
			if (Index == 0 || (Action == TEXT("move") && (!Step.TryGetNumberField(TEXT("toIndex"), Destination)
				|| Destination == 0 || !Stack.Layers.IsValidIndex(Destination))))
			{
				Error = TEXT("The background stays at index zero. Move or remove a non-background layer");
				return false;
			}
			if (Action == TEXT("remove")) Stack.RemoveBlendedLayerAt(Index);
			else if (Index != Destination) Stack.MoveBlendedLayer(Index, Destination);
		}
		else if (Action == TEXT("set") || Action == TEXT("append"))
		{
			for (const TCHAR* Field : {TEXT("layer"), TEXT("blend")})
			{
				const auto Spec = Step.TryGetField(Field);
				if (!Spec) continue;
				const bool bBlend = FCString::Strcmp(Field, TEXT("blend")) == 0;
				if (bBlend && Index == 0)
				{
					Error = TEXT("The background has no blend");
					return false;
				}
				FString Path;
				auto* Function = Spec->TryGetString(Path) ? LoadGraphAsset<UMaterialFunctionInterface>(Path) : nullptr;
				const auto Usage = bBlend ? EMaterialFunctionUsage::MaterialLayerBlend : EMaterialFunctionUsage::MaterialLayer;
				if (!Spec->IsNull() && (!Function || Function->GetMaterialFunctionUsage() != Usage))
				{
					Error = FString::Printf(TEXT("Expected a Material %s asset for '%s'"), bBlend ? TEXT("Layer Blend") : TEXT("Layer"), Field);
					return false;
				}
				if (bBlend) Stack.Blends[Index - 1] = Function;
				else Stack.Layers[Index] = Function;
			}
			bool bVisible;
			if (Step.TryGetBoolField(TEXT("visible"), bVisible))
			{
				if (Index == 0 && !bVisible)
				{
					Error = TEXT("The background must be visible");
					return false;
				}
				Stack.SetBlendedLayerVisibility(Index, bVisible);
			}
			FString Name;
			if (Step.TryGetStringField(TEXT("name"), Name))
			{
				Stack.EditorOnly.LayerNames[Index] = FText::FromString(Name);
			}
		}
		else
		{
			Error = TEXT("Use append, set, move or remove");
			return false;
		}
		Node.Modify();
		Node.DefaultLayers = MoveTemp(Stack);
		return true;
	}

	bool BindMaterialFunction(const FMaterialGraphTarget& Target, UMaterialExpression* Node,
		const FJsonValue& Spec, FString& Error)
	{
		auto* Call = Cast<UMaterialExpressionMaterialFunctionCall>(Node);
		FString Path;
		auto* NewFunction = Spec.TryGetString(Path) ? LoadGraphAsset<UMaterialFunctionInterface>(Path) : nullptr;
		if (!Call || !NewFunction)
		{
			Error = TEXT("A function reference requires a Material Function Call node and a function asset path");
			return false;
		}
		if (Target.Function && NewFunction)
		{
			auto* Editing = Target.Function->ParentFunction ? Target.Function->ParentFunction.Get() : Target.Function;
			if (NewFunction == Editing || NewFunction->IsDependent(Editing))
			{
				Error = TEXT("Material Function call would create a dependency cycle");
				return false;
			}
		}
		if (Call->MaterialFunction == NewFunction) return true;
		Call->Modify();
		// Native rebinding may reconnect consumers of the old output pins.
		for (UMaterialExpression* Other : Target.Nodes())
		{
			if (!Other) continue;
			for (FExpressionInputIterator It{Other}; It; ++It)
			{
				if (It->Expression == Call)
				{
					Other->Modify();
					break;
				}
			}
		}
		if (!Call->SetMaterialFunction(NewFunction))
		{
			Error = TEXT("Unreal refused the Material Function reference");
			return false;
		}
		return true;
	}

	bool ApplyMaterialStep(const FMaterialGraphTarget& Target, const FJsonObject& Step,
		TMap<FString, UMaterialExpression*>& Nodes, FString& Error)
	{
		FString Op, Ref;
		Step.TryGetStringField(TEXT("op"), Op);
		Step.TryGetStringField(TEXT("node"), Ref);
		auto* Node = Nodes.FindRef(Ref);
		if (Op == TEXT("add"))
		{
			FString Type;
			Step.TryGetStringField(TEXT("ref"), Ref);
			Step.TryGetStringField(TEXT("type"), Type);
			auto* Class = FindExpressionClass(Type);
			if (Ref.IsEmpty() || Nodes.Contains(Ref) || !Class)
			{
				Error = TEXT("Add requires a unique ref and a material expression type");
				return false;
			}
			if (!Target.Function && (Class->IsChildOf<UMaterialExpressionFunctionInput>()
				|| Class->IsChildOf<UMaterialExpressionFunctionOutput>()))
			{
				Error = TEXT("Function inputs and outputs belong to a Material Function graph");
				return false;
			}
			Node = UMaterialEditingLibrary::CreateMaterialExpressionEx(
				Target.ExpressionMaterial(), Target.Function, Class, nullptr, 0, 0);
			if (!Node)
			{
				Error = TEXT("Could not create material expression ") + Type;
				return false;
			}
			Node->Function = Target.Function;
			Nodes.Add(Ref, Node);
		}
		if (Op == TEXT("add") || Op == TEXT("move"))
		{
			if (!Node)
			{
				Error = TEXT("Unknown material node: ") + Ref;
				return false;
			}
			double X = Node->MaterialExpressionEditorX, Y = Node->MaterialExpressionEditorY;
			Step.TryGetNumberField(TEXT("x"), X);
			Step.TryGetNumberField(TEXT("y"), Y);
			if (!FMath::IsFinite(X) || !FMath::IsFinite(Y) || FMath::Abs(X) > MAX_int32 || FMath::Abs(Y) > MAX_int32)
			{
				Error = TEXT("Material coordinates are out of range");
				return false;
			}
			Node->Modify();
			Node->MaterialExpressionEditorX = static_cast<int32>(X);
			Node->MaterialExpressionEditorY = static_cast<int32>(Y);
			if (Op == TEXT("move")) return true;
		}
		if (Op == TEXT("add") || Op == TEXT("set"))
		{
			const auto Function = Step.TryGetField(TEXT("function"));
			if (Function && !BindMaterialFunction(Target, Node, *Function, Error)) return false;
			const TSharedPtr<FJsonObject>* Properties = nullptr;
			if (!Step.TryGetObjectField(TEXT("properties"), Properties))
			{
				if (Op == TEXT("add") || Function) return true;
				Error = TEXT("Set requires properties");
				return false;
			}
			UObject* Edited = Ref.IsEmpty() ? &Target.Owner() : Node;
			if (!Edited)
			{
				Error = TEXT("Unknown material node: ") + Ref;
				return false;
			}
			for (const auto& Entry : (*Properties)->Values)
			{
				const FString Name(Entry.Key.Len(), *Entry.Key);
				const auto* Property = Edited->GetClass()->FindPropertyByName(FName(*Name));
				FString Value;
				if (!Property || !Property->HasAnyPropertyFlags(CPF_Edit)
					|| Property->HasAnyPropertyFlags(CPF_Transient | CPF_Deprecated)
					|| IsMaterialLinkProperty(Property)
					|| !Entry.Value->TryGetString(Value))
				{
					Error = TEXT("Expected an editable property and text value: ") + Name;
					return false;
				}
				if (!SetPropertyByName(Edited, Name, Value, Error)) return false;
			}
			return true;
		}
		if (Op == TEXT("layer"))
		{
			if (auto* Layers = Cast<UMaterialExpressionMaterialAttributeLayers>(Node); Layers && Target.Material)
			{
				return ApplyLayerStep(*Layers, Step, Error);
			}
			Error = TEXT("Select a Material Attribute Layers node in a base Material");
			return false;
		}
		if (Op == TEXT("connect") || Op == TEXT("disconnect"))
		{
			FString To, From;
			Step.TryGetStringField(TEXT("to"), To);
			Step.TryGetStringField(TEXT("from"), From);
			auto* Destination = Nodes.FindRef(To);
			auto* Source = Nodes.FindRef(From);
			const auto Spec = Step.TryGetField(TEXT("input"));
			auto* Input = (To.IsEmpty() || Destination) && Spec ? FindPatchInput(Target, Destination, *Spec) : nullptr;
			if (!Input)
			{
				Error = TEXT("Unknown material input");
				return false;
			}
			double Output = 0;
			Step.TryGetNumberField(TEXT("output"), Output);
			if (Op == TEXT("connect") && (!Source || !FMath::IsFinite(Output) || Output < 0
				|| Output >= Source->GetOutputs().Num() || Output != FMath::FloorToDouble(Output)))
			{
				Error = TEXT("Unknown material expression output");
				return false;
			}
			if (Op == TEXT("connect") && Destination && WouldCreateMaterialCycle(*Source, *Destination))
			{
				Error = TEXT("Material expression connection would create a cycle");
				return false;
			}
			if (Destination) Destination->Modify();
			if (Op == TEXT("connect")) Input->Connect(static_cast<int32>(Output), Source);
			else *Input = FExpressionInput();
			return true;
		}
		if (Op == TEXT("delete") && Node)
		{
			for (UMaterialExpression* Expression : Target.Nodes())
			{
				if (!Expression || Expression == Node) continue;
				if (Expression->SubgraphExpression == Node)
				{
					Error = TEXT("Delete the nodes in the subgraph before deleting its owner");
					return false;
				}
			}
			for (UMaterialExpression* Expression : Target.Nodes())
			{
				if (!Expression || Expression == Node) continue;
				for (FExpressionInputIterator It{Expression}; It; ++It)
				{
					if (It->Expression == Node)
					{
						Expression->Modify();
						*It.operator->() = FExpressionInput();
					}
				}
			}
			for (int32 Index = 0; Index < MP_MAX; ++Index)
			{
				if (auto* Input = Target.RootInput(static_cast<EMaterialProperty>(Index));
					Input && Input->Expression == Node)
				{
					*Input = FExpressionInput();
				}
			}
			if (auto* InMaterial = Target.ExpressionMaterial()) InMaterial->RemoveExpressionParameter(Node);
			Target.Expressions().RemoveExpression(Node);
			for (auto It = Nodes.CreateIterator(); It; ++It)
			{
				if (It.Value() == Node) It.RemoveCurrent();
			}
			return true;
		}
		Error = TEXT("Unknown material operation or node: ") + Op + TEXT(" ") + Ref;
		return false;
	}

	bool CompileMaterialPatch(UMaterial& Material, FJsonObject& Result)
	{
		UMaterialEditingLibrary::RecompileMaterial(&Material);
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8
		auto* Resource = Material.GetMaterialResource(GMaxRHIShaderPlatform);
#else
		auto* Resource = Material.GetMaterialResource(GMaxRHIFeatureLevel);
#endif
		if (GUsingNullRHI)
		{
			Result.SetStringField(TEXT("shaderStatus"), TEXT("unavailable"));
			return true;
		}
		if (!Resource)
		{
			Result.SetStringField(TEXT("shaderStatus"), TEXT("failed"));
			Result.SetArrayField(TEXT("shaderErrors"), { MakeShared<FJsonValueString>(TEXT("No shader resource for the editor platform")) });
			return false;
		}
		Resource->FinishCompilation();
		TArray<TSharedPtr<FJsonValue>> Errors;
		for (const FString& Error : Resource->GetCompileErrors())
		{
			Errors.Add(MakeShared<FJsonValueString>(Error));
		}
		const bool bSuccess = Errors.IsEmpty() && Resource->GetGameThreadShaderMap();
		if (!Errors.IsEmpty()) Result.SetArrayField(TEXT("shaderErrors"), MoveTemp(Errors));
		Result.SetStringField(TEXT("shaderStatus"), bSuccess ? TEXT("compiled") : TEXT("failed"));
		return bSuccess;
	}

	bool ValidateFunctionSignature(const FMaterialGraphTarget& Target, FString& Error)
	{
		TSet<FName> Inputs, Outputs;
		for (const UMaterialExpression* Expression : Target.Nodes())
		{
			const auto* Input = Cast<UMaterialExpressionFunctionInput>(Expression);
			const auto* Output = Cast<UMaterialExpressionFunctionOutput>(Expression);
			if (!Input && !Output) continue;
			const FName Name = Input ? Input->InputName : Output->OutputName;
			auto& Names = Input ? Inputs : Outputs;
			if (Name.IsNone() || Names.Contains(Name))
			{
				Error = TEXT("Function port names must be nonempty and unique on each side: ") + Name.ToString();
				return false;
			}
			Names.Add(Name);
		}
		if (Outputs.IsEmpty())
		{
			Error = TEXT("A Material Function requires an output");
			return false;
		}
		return true;
	}

	bool VerifySavedMaterial(UObject& Asset, const FJsonObject& Expected)
	{
		const FString Source = FPackageName::LongPackageNameToFilename(Asset.GetOutermost()->GetName(), TEXT(".uasset"));
		const FString CopyName = TEXT("/Temp/K2MaterialVerify/") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
		const FString File = FPackageName::LongPackageNameToFilename(CopyName, TEXT(".uasset"));
		if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(File), true)
			|| IFileManager::Get().Copy(*File, *Source) != COPY_OK)
		{
			return false;
		}
		UPackage* Copy = DiffUtils::LoadPackageForDiff(FPackagePath::FromLocalPath(File), FPackagePath::FromLocalPath(Source));
		const auto Saved = Copy ? FindObjectFast<UObject>(Copy, Asset.GetFName()) : nullptr;
		const bool bVerified = Saved && Saved->GetClass() == Asset.GetClass()
			&& MaterialChanges(Expected, *CaptureMaterial(FMaterialGraphTarget(*Saved), true), 1)->Values.IsEmpty();
		if (Copy) ResetLoaders(Copy);
		IFileManager::Get().Delete(*File);
		return bVerified;
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleMaterialInspect(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Id;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path))
	{
		return Refuse(TEXT("missing_path"), TEXT("Provide a Material or Material Function path"));
	}
	auto* Asset = LoadGraphAsset(Path);
	if (!Cast<UMaterial>(Asset) && !Cast<UMaterialFunction>(Asset)) return Refuse(TEXT("material_not_found"), Path);
	auto* Editor = FindOpenMaterialEditor(*Asset);
	const FMaterialGraphTarget Target(*Asset, Editor ? Cast<UMaterial>(Editor->GetMaterialInterface()) : nullptr);
	Params->TryGetStringField(TEXT("node"), Id);
	bool bProperties = !Id.IsEmpty();
	Params->TryGetBoolField(TEXT("properties"), bProperties);
	const auto Result = CaptureMaterial(Target, bProperties);
	if (!Id.IsEmpty())
	{
		if (const auto Node = Result->GetObjectField(TEXT("nodes"))->TryGetField(Id))
		{
			const auto Detail = Node->AsObject().ToSharedRef();
			Detail->SetStringField(TEXT("id"), Id);
			Detail->SetStringField(TEXT("path"), Asset->GetPathName());
			return MCPResponse::Ok(Detail);
		}
		return Refuse(TEXT("material_node_not_found"), Id);
	}
	Result->SetStringField(TEXT("path"), Asset->GetPathName());
	Result->SetBoolField(TEXT("editorPreview"), &Target.Owner() != Asset);
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleMaterialPatch(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Mode = TEXT("preview");
	const TArray<TSharedPtr<FJsonValue>>* Steps = nullptr;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path)
		|| !Params->TryGetArrayField(TEXT("steps"), Steps) || Steps->IsEmpty() || Steps->Num() > 64)
	{
		return Refuse(TEXT("invalid_material_patch"), TEXT("Provide a path and 1 to 64 steps"));
	}
	Params->TryGetStringField(TEXT("mode"), Mode);
	const bool bPreview = Mode == TEXT("preview");
	const bool bSave = Mode == TEXT("save");
	if (!bPreview && !bSave && Mode != TEXT("apply"))
	{
		return Refuse(TEXT("invalid_mode"), TEXT("Use preview, apply or save"));
	}
	auto* Asset = LoadGraphAsset(Path);
	if (!Cast<UMaterial>(Asset) && !Cast<UMaterialFunction>(Asset)) return Refuse(TEXT("material_not_found"), Path);
	if (!GEditor || GEditor->PlayWorld || !GEditor->CanTransact() || !GEditor->Trans
		|| GEditor->IsTransactionActive() || GIsTransacting)
	{
		return Refuse(TEXT("material_not_editable"), TEXT("An independent editor transaction is required"));
	}
	auto* Editor = FindOpenMaterialEditor(*Asset);
	const FMaterialGraphTarget Target(*Asset, Editor ? Cast<UMaterial>(Editor->GetMaterialInterface()) : nullptr);
	if (Editor && &Target.Owner() == Asset)
	{
		return Refuse(TEXT("material_editor_unavailable"), TEXT("Could not resolve the open editor graph"));
	}
	if (bSave && Editor)
	{
		return Refuse(TEXT("material_editor_open"), TEXT("Use apply, then save in the open Material Editor, or close the tab before using save mode"));
	}
	const auto Result = MakeShared<FJsonObject>();
	TSharedPtr<FJsonObject> Capture;
	const TSharedPtr<FJsonObject>* CaptureSpec = nullptr;
	if (Params->TryGetObjectField(TEXT("capture"), CaptureSpec))
	{
		if (Target.Function)
		{
			return Refuse(TEXT("material_function_capture"), TEXT("Capture a Material or Material Instance that uses the function"));
		}
		Capture = MakeShared<FJsonObject>(**CaptureSpec);
		Capture->SetStringField(TEXT("path"), Path);
		const auto Image = HandleMaterialPreview(Capture);
		if (!Image->GetBoolField(TEXT("ok"))) return Image;
		Result->SetObjectField(TEXT("beforeImage"), Image->GetObjectField(TEXT("result")));
	}
	const bool bWasDirty = Target.Owner().GetOutermost()->IsDirty();
	const FGuid OldFunctionState = Target.Function ? Target.Function->StateId : FGuid();
	const auto Before = CaptureMaterial(Target, true);
	auto Transaction = MakeUnique<FScopedTransaction>(NSLOCTEXT("K2Workbench", "MaterialPatch", "MCP: Edit Material Graph"));
	const FGuid Id = GEditor->Trans->GetUndoContext(false).TransactionId;
	if (!Id.IsValid()) return Refuse(TEXT("material_not_editable"), TEXT("Could not start the transaction"));
	Target.Modify();
	bool bCompiled = false;
	auto RollBack = [&]()
	{
		Transaction.Reset();
		UTransactor* Undo = GEditor->Trans;
		const int32 Index = Undo->FindTransactionIndex(Id);
		const FTransaction* Record = Index != INDEX_NONE ? Undo->GetTransaction(Index) : nullptr;
		const bool bUndone = Index == INDEX_NONE || (Record && !Record->HasExpired()
			&& Undo->GetUndoContext().TransactionId == Id && GEditor->UndoTransaction(false));
		if (bUndone)
		{
			if (auto* Graph = Target.Graph()) Graph->RebuildGraph();
			if (bCompiled)
			{
				if (Target.Material) UMaterialEditingLibrary::RecompileMaterial(Target.Material);
				else
				{
					UMaterialEditingLibrary::UpdateMaterialFunction(Target.Function);
					Target.Function->StateId = OldFunctionState;
				}
			}
			Target.Owner().GetOutermost()->SetDirtyFlag(bWasDirty);
		}
		return bUndone && MaterialChanges(*Before, *CaptureMaterial(Target, true), 1)->Values.IsEmpty();
	};
	TMap<FString, UMaterialExpression*> Nodes;
	for (UMaterialExpression* Expression : Target.Nodes())
	{
		if (Expression) Nodes.Add(ExpressionId(*Expression), Expression);
	}
	for (int32 Index = 0; Index < Steps->Num(); ++Index)
	{
		const TSharedPtr<FJsonObject>* Step = nullptr;
		FString Error = TEXT("A step must be an object");
		if (!(*Steps)[Index]->TryGetObject(Step) || !ApplyMaterialStep(Target, **Step, Nodes, Error))
		{
			Result->SetNumberField(TEXT("step"), Index + 1);
			Result->SetBoolField(TEXT("rolledBack"), RollBack());
			return MCPResponse::Fail(Result, TEXT("material_patch_failed"), Error);
		}
	}
	if (Target.Function)
	{
		FString Error;
		if (!ValidateFunctionSignature(Target, Error))
		{
			Result->SetBoolField(TEXT("rolledBack"), RollBack());
			return MCPResponse::Fail(Result, TEXT("material_function_signature_invalid"), Error);
		}
		Result->SetStringField(TEXT("shaderStatus"), TEXT("requires_material"));
	}
	const auto After = CaptureMaterial(Target, true);
	Result->SetObjectField(TEXT("changes"), MaterialChanges(*Before, *After, 3));
	Result->SetBoolField(TEXT("saved"), false);
	Result->SetStringField(TEXT("mode"), Mode);
	if (Target.Material && (!bPreview || Capture))
	{
		bCompiled = true;
		if (!CompileMaterialPatch(*Target.Material, *Result))
		{
			Result->SetBoolField(TEXT("rolledBack"), RollBack());
			return MCPResponse::Fail(Result, TEXT("material_compile_failed"), TEXT("Shader compilation failed"));
		}
	}
	if (Capture)
	{
		const auto Image = HandleMaterialPreview(Capture);
		if (!Image->GetBoolField(TEXT("ok")))
		{
			Result->SetBoolField(TEXT("rolledBack"), RollBack());
			return MCPResponse::Fail(Result, TEXT("material_patch_capture_failed"), Image->GetStringField(TEXT("error")));
		}
		Result->SetObjectField(TEXT("afterImage"), Image->GetObjectField(TEXT("result")));
	}
	if (bPreview)
	{
		const bool bRolledBack = RollBack();
		Result->SetBoolField(TEXT("rolledBack"), bRolledBack);
		return bRolledBack ? MCPResponse::Ok(Result)
			: MCPResponse::Fail(Result, TEXT("material_rollback_failed"), TEXT("Check the open material"));
	}
	if (auto* Graph = Target.Graph()) Graph->RebuildGraph();
	if (Editor)
	{
		Editor->MarkMaterialDirty();
		Editor->NotifyExternalMaterialChange();
	}
	else if (Target.Function)
	{
		bCompiled = true;
		UMaterialEditingLibrary::UpdateMaterialFunction(Target.Function);
	}
	Transaction.Reset();
	if (bSave)
	{
		auto& Files = IFileManager::Get();
		const FString PackageFile = FPackageName::LongPackageNameToFilename(Asset->GetOutermost()->GetName(), TEXT(".uasset"));
		const bool bHadFile = Files.FileExists(*PackageFile);
		const FString Backup = PackageFile + TEXT(".") + FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".tmp");
		if (bHadFile && Files.Copy(*Backup, *PackageFile) != COPY_OK)
		{
			Result->SetBoolField(TEXT("rolledBack"), RollBack());
			return MCPResponse::Fail(Result, TEXT("material_backup_failed"), TEXT("Could not preserve the previous package"));
		}
		bool bKeepBackup = false;
		ON_SCOPE_EXIT { if (bHadFile && !bKeepBackup) Files.Delete(*Backup, false, true); };
		const auto SaveParams = MakeShared<FJsonObject>();
		SaveParams->SetStringField(TEXT("path"), Asset->GetPathName());
		const auto Save = HandleSaveAsset(SaveParams);
		if (!Save->GetBoolField(TEXT("ok")))
		{
			Result->SetBoolField(TEXT("rolledBack"), RollBack());
			return MCPResponse::Fail(Result, TEXT("material_save_failed"), Save->GetStringField(TEXT("error")));
		}
		Result->SetBoolField(TEXT("saved"), true);
		const bool bVerified = VerifySavedMaterial(*Asset, *CaptureMaterial(Target, true));
		Result->SetBoolField(TEXT("verified"), bVerified);
		if (!bVerified)
		{
			const bool bRestored = bHadFile ? Files.Move(*PackageFile, *Backup, true)
				: Files.Delete(*PackageFile, false);
			bKeepBackup = bHadFile && !bRestored;
			if (bKeepBackup) Result->SetStringField(TEXT("backup"), Backup);
			Result->SetBoolField(TEXT("saved"), !bRestored);
			Result->SetBoolField(TEXT("rolledBack"), RollBack() && bRestored);
			return MCPResponse::Fail(Result, TEXT("material_save_verification_failed"), TEXT("Saved graph did not match the edited material"));
		}
	}
	return MCPResponse::Ok(Result);
}
