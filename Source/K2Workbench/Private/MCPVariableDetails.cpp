#include "MCPVariableDetails.h"

#include "Algo/Find.h"
#include "BlueprintTypes.h"
#include "Dom/JsonObject.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "GameFramework/Actor.h"
#include "INotifyFieldValueChanged.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Math/UnitConversion.h"
#include "Misc/DefaultValueHelper.h"
#include "SupportedRangeTypes.h"

namespace MCPVariableDetails
{
enum class EStorage
{
	Flag, InvertedFlag, Boolean, Presence, Text, Range, Category, Replication, Condition, NotifyTargets
};

struct FField
{
	const TCHAR* Name;
	EStorage Storage;
	uint64 Mask = 0;
	const TCHAR* Key = nullptr;

	bool IsBoolean() const
	{
		return Storage == EStorage::Flag || Storage == EStorage::InvertedFlag
			|| Storage == EStorage::Boolean || Storage == EStorage::Presence;
	}
};

// The editor distinguishes boolean metadata ("true") from markers whose value may be empty.
static const FField Fields[] = {
	{TEXT("instanceEditable"), EStorage::InvertedFlag, CPF_DisableEditOnInstance},
	{TEXT("blueprintReadOnly"), EStorage::Flag, CPF_BlueprintReadOnly},
	{TEXT("exposeToCinematics"), EStorage::Flag, CPF_Interp},
	{TEXT("config"), EStorage::Flag, CPF_Config},
	{TEXT("transient"), EStorage::Flag, CPF_Transient},
	{TEXT("saveGame"), EStorage::Flag, CPF_SaveGame},
	{TEXT("advancedDisplay"), EStorage::Flag, CPF_AdvancedDisplay},
	{TEXT("deprecated"), EStorage::Flag, CPF_Deprecated},
	{TEXT("private"), EStorage::Boolean, 0, TEXT("BlueprintPrivate")},
	{TEXT("exposeOnSpawn"), EStorage::Boolean, 0, TEXT("ExposeOnSpawn")},
	{TEXT("show3DWidget"), EStorage::Boolean, 0, TEXT("MakeEditWidget")},
	{TEXT("multiLine"), EStorage::Boolean, 0, TEXT("MultiLine")},
	{TEXT("bitmask"), EStorage::Presence, 0, TEXT("Bitmask")},
	{TEXT("fieldNotify"), EStorage::Presence, 0, TEXT("FieldNotify")},
	{TEXT("fieldNotifyTargets"), EStorage::NotifyTargets, 0, TEXT("FieldNotify")},
	{TEXT("tooltip"), EStorage::Text, 0, TEXT("Tooltip")},
	{TEXT("deprecationMessage"), EStorage::Text, 0, TEXT("DeprecationMessage")},
	{TEXT("bitmaskEnum"), EStorage::Text, 0, TEXT("BitmaskEnum")},
	{TEXT("getOptions"), EStorage::Text, 0, TEXT("GetOptions")},
	{TEXT("units"), EStorage::Text, 0, TEXT("ForceUnits")},
	{TEXT("uiMin"), EStorage::Range, 0, TEXT("UIMin")},
	{TEXT("uiMax"), EStorage::Range, 0, TEXT("UIMax")},
	{TEXT("clampMin"), EStorage::Range, 0, TEXT("ClampMin")},
	{TEXT("clampMax"), EStorage::Range, 0, TEXT("ClampMax")},
	{TEXT("category"), EStorage::Category},
	{TEXT("replication"), EStorage::Replication},
	{TEXT("replicationCondition"), EStorage::Condition},
};

static FString Boolean(bool bValue)
{
	return bValue ? TEXT("true") : TEXT("false");
}

FString ReplicationMode(const FBPVariableDescription& Variable)
{
	if ((Variable.PropertyFlags & CPF_RepNotify) != 0) return TEXT("repnotify");
	return (Variable.PropertyFlags & CPF_Net) != 0 ? TEXT("replicated") : TEXT("none");
}

static FString Read(const FField& Field, const FBPVariableDescription& Variable)
{
	switch (Field.Storage)
	{
	case EStorage::Flag:
		return Boolean((Variable.PropertyFlags & Field.Mask) != 0);
	case EStorage::InvertedFlag:
		return Boolean((Variable.PropertyFlags & (CPF_Edit | Field.Mask)) == CPF_Edit);
	case EStorage::Category:
		return Variable.Category.ToString();
	case EStorage::Replication:
		return ReplicationMode(Variable);
	case EStorage::Condition:
		return StaticEnum<ELifetimeCondition>()->GetNameStringByValue(Variable.ReplicationCondition);
	default:
		const FName Key(Field.Key);
		const bool bPresent = Variable.HasMetaData(Key);
		if (Field.Storage == EStorage::Presence) return Boolean(bPresent);
		const FString Value = bPresent ? Variable.GetMetaData(Key) : FString();
		return Field.Storage == EStorage::Boolean ? Boolean(Value.ToBool()) : Value;
	}
}

void Describe(const FBPVariableDescription& Variable, FJsonObject& Out)
{
	for (const FField& Field : Fields)
	{
		const FString Value = Read(Field, Variable);
		if (Field.IsBoolean())
		{
			Out.SetBoolField(Field.Name, Value == TEXT("true"));
		}
		else if (!Value.IsEmpty() && !(Field.Storage == EStorage::Condition && Value == TEXT("COND_None")) && Field.Storage != EStorage::Replication)
		{
			Out.SetStringField(Field.Name, Value);
		}
	}
	Out.SetBoolField(TEXT("replicated"), (Variable.PropertyFlags & CPF_Net) != 0);
	if (!Variable.RepNotifyFunc.IsNone()) Out.SetStringField(TEXT("repNotify"), Variable.RepNotifyFunc.ToString());
}

static bool Supports(const FField& Field, const FEdGraphPinType& Type, UBlueprint& Blueprint)
{
	const FString Name(Field.Name);
	const FName Category = Type.PinCategory;
	const UObject* Subtype = Type.PinSubCategoryObject.Get();
	const bool bScalar = !Type.IsContainer();
	const bool bReal = Category == UEdGraphSchema_K2::PC_Real || Category == UEdGraphSchema_K2::PC_Float
		|| Category == UEdGraphSchema_K2::PC_Double;
	if (Field.Storage == EStorage::Range)
	{
		return bScalar && (Category == UEdGraphSchema_K2::PC_Int || bReal
			|| (Category == UEdGraphSchema_K2::PC_Byte && !Subtype)
			|| (Category == UEdGraphSchema_K2::PC_Struct && Subtype && RangeVisibilityUtils::StructsSupportingRangeVisibility.Contains(Subtype->GetFName())));
	}
	if (Name == TEXT("units")) return bScalar && (Category == UEdGraphSchema_K2::PC_Int || Category == UEdGraphSchema_K2::PC_Int64 || bReal);
	if (Name == TEXT("bitmask") || Name == TEXT("bitmaskEnum")) return bScalar && Category == UEdGraphSchema_K2::PC_Int;
	if (Name == TEXT("getOptions")) return bScalar && (Category == UEdGraphSchema_K2::PC_Name || Category == UEdGraphSchema_K2::PC_String);
	if (Name == TEXT("multiLine"))
	{
		const FName Element = Type.IsMap() ? Type.PinValueType.TerminalCategory : Category;
		return Element == UEdGraphSchema_K2::PC_String || Element == UEdGraphSchema_K2::PC_Text;
	}
	if (Name == TEXT("config")) return !bScalar || (Category != UEdGraphSchema_K2::PC_Object && Category != UEdGraphSchema_K2::PC_Interface);
	if (Name == TEXT("show3DWidget"))
	{
		return (bScalar || Type.IsArray()) && Category == UEdGraphSchema_K2::PC_Struct && Subtype
			&& (Subtype->GetFName() == NAME_Vector || Subtype->GetFName() == NAME_Transform);
	}
	if (Name == TEXT("exposeToCinematics"))
	{
		const UClass* Class = Cast<UClass>(Subtype);
		return bScalar && (Category == UEdGraphSchema_K2::PC_Int || Category == UEdGraphSchema_K2::PC_Byte
			|| Category == UEdGraphSchema_K2::PC_Boolean || Category == UEdGraphSchema_K2::PC_String || bReal
			|| (Category == UEdGraphSchema_K2::PC_Object && Class && Class->IsChildOf(AActor::StaticClass()))
			|| (Category == UEdGraphSchema_K2::PC_Struct && Subtype && (Subtype->GetFName() == NAME_Vector
				|| Subtype->GetFName() == NAME_Transform || Subtype->GetFName() == NAME_Color || Subtype->GetFName() == NAME_LinearColor)));
	}
	if (Name == TEXT("exposeOnSpawn")) return UEdGraphSchema_K2::FindSetVariableByNameFunction(Type) != nullptr;
	if (Name == TEXT("fieldNotify") || Name == TEXT("fieldNotifyTargets"))
	{
		return FBlueprintEditorUtils::ImplementsInterface(&Blueprint, true, UNotifyFieldValueChanged::StaticClass());
	}
	if (Field.Storage == EStorage::Replication || Field.Storage == EStorage::Condition)
	{
		return !Type.IsSet() && !Type.IsMap() && Category != UEdGraphSchema_K2::PC_MCDelegate;
	}
	return true;
}

bool FEdits::Add(const FString& Field, FString& Value, UBlueprint& Blueprint, const FBPVariableDescription& Variable, FString& Error)
{
	const FField* Spec = Algo::FindBy(Fields, Field, &FField::Name);
	if (!Spec || !Field.Equals(Spec->Name, ESearchCase::CaseSensitive))
	{
		Error = TEXT("Unknown Blueprint variable setting: ") + Field;
		return false;
	}
	if (Spec->IsBoolean())
	{
		Value.ToLowerInline();
		if (Value != TEXT("true") && Value != TEXT("false"))
		{
			Error = Field + TEXT(" must be true or false");
			return false;
		}
	}
	else if (Spec->Storage == EStorage::Category)
	{
		if (Value.Contains(TEXT("\n")) || Value.Contains(TEXT("\r")))
		{
			Error = TEXT("Category must be on one line");
			return false;
		}
		Value.TrimStartAndEndInline();
		if (Value.IsEmpty()) Value = UEdGraphSchema_K2::VR_DefaultCategory.ToString();
	}
	else if (Spec->Storage == EStorage::Range && !Value.IsEmpty())
	{
		double Number;
		if (!FDefaultValueHelper::ParseDouble(Value, Number) || !FMath::IsFinite(Number))
		{
			Error = Field + TEXT(" must be a finite number or empty");
			return false;
		}
	}
	else if (Field == TEXT("units") && !Value.IsEmpty())
	{
		if (Value == TEXT("None")) Value.Reset();
		else if (!FUnitConversion::UnitFromString(*Value).IsSet())
		{
			Error = TEXT("Unknown units: ") + Value;
			return false;
		}
	}
	else if (Field == TEXT("bitmaskEnum") && !Value.IsEmpty())
	{
		if (Value.Len() >= NAME_SIZE)
		{
			Error = TEXT("bitmaskEnum path is too long");
			return false;
		}
		const UEnum* Enum = RustUAsset::ResolveBlueprintEnum(Value, Error);
		if (!Enum || !Enum->HasMetaData(TEXT("Bitflags")) || !UEdGraphSchema_K2::IsAllowableBlueprintVariableType(Enum))
		{
			Error = TEXT("Expected a Blueprint bitmask enum: ") + Value;
			return false;
		}
		Value = Enum->GetPathName();
	}
	else if (Spec->Storage == EStorage::Condition)
	{
		if (!Value.StartsWith(TEXT("COND_"))) Value = TEXT("COND_") + Value;
		const UEnum* Enum = StaticEnum<ELifetimeCondition>();
		const int32 Index = Value.Len() < NAME_SIZE ? Enum->GetIndexByNameString(Value) : INDEX_NONE;
		if (Index == INDEX_NONE || Enum->HasMetaData(TEXT("Hidden"), Index))
		{
			Error = TEXT("Unknown or hidden replication condition: ") + Value;
			return false;
		}
		Value = Enum->GetNameStringByIndex(Index);
	}
	else if (Spec->Storage == EStorage::Replication)
	{
		Value.ToLowerInline();
		if (Value != TEXT("none") && Value != TEXT("replicated") && Value != TEXT("repnotify"))
		{
			Error = TEXT("replication must be none, replicated or repnotify");
			return false;
		}
		if (Value == TEXT("repnotify") && ReplicationMode(Variable) != Value)
		{
			const FString Function = TEXT("OnRep_") + Variable.VarName.ToString();
			if (Function.Len() >= NAME_SIZE || !FName::IsValidXName(Function, INVALID_OBJECTNAME_CHARACTERS))
			{
				Error = TEXT("Invalid OnRep_ function name");
				return false;
			}
			const FName Notify(*Function);
			const UFunction* Existing = Blueprint.SkeletonGeneratedClass ? Blueprint.SkeletonGeneratedClass->FindFunctionByName(Notify) : nullptr;
			if ((Existing && (Existing->NumParms != 0 || Existing->GetOwnerClass() != Blueprint.SkeletonGeneratedClass))
				|| FBlueprintEditorUtils::FindNewVariableIndex(&Blueprint, Notify) != INDEX_NONE
				|| (FindObject<UObject>(&Blueprint, *Function) && !Blueprint.FunctionGraphs.ContainsByPredicate([Notify](const auto& Graph)
					{ return Graph && Graph->GetFName() == Notify; })))
			{
				Error = TEXT("Cannot use an incompatible name for RepNotify: ") + Function;
				return false;
			}
		}
	}
	const bool bClearing = Spec->IsBoolean() ? Value == TEXT("false") :
		Value.IsEmpty() || (Spec->Storage == EStorage::Condition && Value == TEXT("COND_None"))
		|| (Spec->Storage == EStorage::Replication && Value == TEXT("none"));
	if (!bClearing && !Supports(*Spec, Variable.VarType, Blueprint))
	{
		Error = Field + TEXT(" is unavailable for this variable type or Blueprint");
		return false;
	}
	if (Field == TEXT("show3DWidget") && Value == TEXT("true"))
	{
		const FString* Setting = Values.Find(TEXT("instanceEditable"));
		if (Setting ? *Setting == TEXT("false") : (Variable.PropertyFlags & CPF_DisableEditOnInstance) != 0)
		{
			Error = TEXT("show3DWidget requires instanceEditable to be enabled first");
			return false;
		}
	}
	if (Field == TEXT("fieldNotifyTargets") && !Value.IsEmpty())
	{
		TArray<FString> Targets;
		Value.ParseIntoArray(Targets, TEXT("|"), false);
		if (Targets.ContainsByPredicate([](const FString& Target) { return Target.IsEmpty() || Target.Len() >= NAME_SIZE; }))
		{
			Error = TEXT("Expected fieldNotifyTargets names separated by |");
			return false;
		}
		const FString* Setting = Values.Find(TEXT("fieldNotify"));
		if (Setting ? *Setting == TEXT("false") : !Variable.HasMetaData(FBlueprintMetadata::MD_FieldNotify))
		{
			Error = TEXT("fieldNotifyTargets requires fieldNotify to be enabled first");
			return false;
		}
	}
	if (Spec->Storage == EStorage::Condition && Value != TEXT("COND_None"))
	{
		const FString* Mode = Values.Find(TEXT("replication"));
		if (Mode ? *Mode == TEXT("none") : !(Variable.PropertyFlags & CPF_Net))
		{
			Error = TEXT("replicationCondition requires replication to be enabled first");
			return false;
		}
	}
	Values.Add(Field, Value);
	return true;
}

bool FEdits::Parse(const FJsonObject& Params, UBlueprint& Blueprint, const FBPVariableDescription& Variable, FString& Error)
{
	for (const FField& Spec : Fields)
	{
		FString Field(Spec.Name);
		if (!Params.HasField(Field)) continue;
		FString Value;
		if (Spec.IsBoolean() && Params.HasTypedField<EJson::Boolean>(Field))
		{
			Value = Boolean(Params.GetBoolField(Field));
		}
		else if (Spec.Storage == EStorage::Range && Params.HasTypedField<EJson::Number>(Field))
		{
			Value = FString::Printf(TEXT("%.15g"), Params.GetNumberField(Field));
		}
		else if (!Spec.IsBoolean() && Params.HasTypedField<EJson::String>(Field))
		{
			Value = Params.GetStringField(Field);
		}
		else
		{
			Error = Field + (Spec.IsBoolean() ? TEXT(" must be a boolean") : TEXT(" must be a string"));
			return false;
		}
		if (!Add(Field, Value, Blueprint, Variable, Error)) return false;
	}
	// Older bridge callers supplied two booleans on add_variable.
	if (!Values.Contains(TEXT("replication")) && (Params.HasField(TEXT("repNotify")) || Params.HasField(TEXT("replicated"))))
	{
		bool bReplicated = false, bNotify = false;
		Params.TryGetBoolField(TEXT("replicated"), bReplicated);
		Params.TryGetBoolField(TEXT("repNotify"), bNotify);
		FString Field(TEXT("replication"));
		FString Mode = bNotify ? TEXT("repnotify") : (bReplicated ? TEXT("replicated") : TEXT("none"));
		if (!Add(Field, Mode, Blueprint, Variable, Error)) return false;
	}
	return true;
}

static void WriteField(const FField& Field, const FString& Value, FBPVariableDescription& Variable)
{
	const bool bEnabled = Value == TEXT("true");
	switch (Field.Storage)
	{
	case EStorage::Flag:
	case EStorage::InvertedFlag:
		if (bEnabled != (Field.Storage == EStorage::InvertedFlag)) Variable.PropertyFlags |= Field.Mask;
		else Variable.PropertyFlags &= ~Field.Mask;
		break;
	case EStorage::Category:
		Variable.Category = FText::FromString(Value);
		break;
	case EStorage::Condition:
		Variable.ReplicationCondition = static_cast<ELifetimeCondition>(StaticEnum<ELifetimeCondition>()->GetValueByNameString(Value));
		break;
	case EStorage::Replication:
		Variable.PropertyFlags &= ~(CPF_Net | CPF_RepNotify);
		Variable.RepNotifyFunc = NAME_None;
		if (Value != TEXT("none")) Variable.PropertyFlags |= CPF_Net;
		else Variable.ReplicationCondition = COND_None;
		if (Value == TEXT("repnotify"))
		{
			Variable.PropertyFlags |= CPF_RepNotify;
			Variable.RepNotifyFunc = FName(*(TEXT("OnRep_") + Variable.VarName.ToString()));
		}
		break;
	default:
		const FName Key(Field.Key);
		if (Field.IsBoolean() ? !bEnabled : (Value.IsEmpty() && Field.Storage != EStorage::NotifyTargets))
		{
			Variable.RemoveMetaData(Key);
		}
		else
		{
			Variable.SetMetaData(Key, Field.Storage == EStorage::Presence ? FString() : Value);
		}
		break;
	}
}

bool FEdits::Apply(UBlueprint& Blueprint, int32 Index) const
{
	FBPVariableDescription& Variable = Blueprint.NewVariables[Index];
	bool bChanged = false;
	bool bRemoveNotify = false, bCreateRepNotify = false, bRefreshSpawn = false;
	for (const FField& Field : Fields)
	{
		const FString* Value = Values.Find(Field.Name);
		if (!Value || Read(Field, Variable).Equals(*Value, ESearchCase::CaseSensitive)) continue;
		if (!bChanged) Blueprint.Modify();
		bChanged = true;
		WriteField(Field, *Value, Variable);
		const FString Name(Field.Name);
		if ((Name == TEXT("instanceEditable") && *Value == TEXT("false"))
			|| (Name == TEXT("blueprintReadOnly") && *Value == TEXT("true")))
		{
			Variable.RemoveMetaData(TEXT("MakeEditWidget"));
		}
		if (Name == TEXT("fieldNotify") && *Value == TEXT("false")) bRemoveNotify = true;
		if (Name == TEXT("replication") && *Value == TEXT("repnotify")) bCreateRepNotify = true;
		if (Name == TEXT("exposeOnSpawn")) bRefreshSpawn = true;
	}

	// Editor helpers can regenerate the skeleton. Do not retain a descriptor reference across them.
	if (!bChanged) return false;
	const FName Member = Variable.VarName;
	const FName Notify = Variable.RepNotifyFunc;
	if (bRemoveNotify) FBlueprintEditorUtils::RemoveFieldNotifyFromAllMetadata(&Blueprint, Member);
	if (bCreateRepNotify && !Blueprint.FunctionGraphs.ContainsByPredicate([Notify](const auto& Graph)
		{ return Graph && Graph->GetFName() == Notify; }))
	{
		UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(&Blueprint, Notify, UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
		FBlueprintEditorUtils::AddFunctionGraph<UClass>(&Blueprint, Graph, true, nullptr);
	}
	if (bRefreshSpawn)
	{
		// The engine also refreshes pins on existing Spawn Actor nodes for this metadata key.
		if (Values[TEXT("exposeOnSpawn")] == TEXT("true"))
		{
			FBlueprintEditorUtils::SetBlueprintVariableMetaData(&Blueprint, Member, nullptr, FBlueprintMetadata::MD_ExposeOnSpawn, TEXT("true"));
		}
		else
		{
			FBlueprintEditorUtils::RemoveBlueprintVariableMetaData(&Blueprint, Member, nullptr, FBlueprintMetadata::MD_ExposeOnSpawn);
		}
	}
	return true;
}
}
