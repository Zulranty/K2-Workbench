#include "BlueprintTypes.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Engine/UserDefinedEnum.h"
#include "StructUtils/UserDefinedStruct.h"

#include "EdGraphSchema_K2.h"
#include "GameFramework/Actor.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Misc/PackageName.h"

namespace RustUAsset
{
namespace
{
FString TypeObjectPath(const FString& Path)
{
	if (Path.Contains(TEXT(".")) || !FPackageName::IsValidLongPackageName(Path) || Path.StartsWith(TEXT("/Script/"))) return Path;
	return Path + TEXT(".") + FPackageName::GetLongPackageAssetName(Path);
}

bool ParseTerminal(const FString& Descriptor, FEdGraphPinType& Type, FString& Error)
{
	const FString Name = Descriptor.TrimStartAndEnd();
	const FString Lower = Name.ToLower();
	static const TMap<FString, FName> Categories = {
		{TEXT("bool"), UEdGraphSchema_K2::PC_Boolean}, {TEXT("boolean"), UEdGraphSchema_K2::PC_Boolean},
		{TEXT("int"), UEdGraphSchema_K2::PC_Int}, {TEXT("int32"), UEdGraphSchema_K2::PC_Int}, {TEXT("integer"), UEdGraphSchema_K2::PC_Int},
		{TEXT("int64"), UEdGraphSchema_K2::PC_Int64}, {TEXT("byte"), UEdGraphSchema_K2::PC_Byte},
		{TEXT("name"), UEdGraphSchema_K2::PC_Name}, {TEXT("string"), UEdGraphSchema_K2::PC_String},
		{TEXT("text"), UEdGraphSchema_K2::PC_Text}
	};
	if (const auto* Category = Categories.Find(Lower))
	{
		Type.PinCategory = *Category;
		return true;
	}
	if (Lower == TEXT("float") || Lower == TEXT("double") || Lower == TEXT("real"))
	{
		Type.PinCategory = UEdGraphSchema_K2::PC_Real;
		Type.PinSubCategory = Lower == TEXT("float") ? UEdGraphSchema_K2::PC_Float : UEdGraphSchema_K2::PC_Double;
		return true;
	}

	FString Kind, Path;
	if (Lower == TEXT("vector") || Lower == TEXT("rotator") || Lower == TEXT("transform"))
	{
		Kind = TEXT("struct");
		Path = Name;
	}
	else
	{
		Name.Split(TEXT(":"), &Kind, &Path);
		Kind = Kind.TrimStartAndEnd().ToLower();
		Path.TrimStartAndEndInline();
	}
	if (Kind == TEXT("struct"))
	{
		Type.PinCategory = UEdGraphSchema_K2::PC_Struct;
		Type.PinSubCategoryObject = ResolveBlueprintStruct(Path, Error);
		return Type.PinSubCategoryObject.IsValid();
	}
	if (Kind == TEXT("enum"))
	{
		Type.PinCategory = UEdGraphSchema_K2::PC_Byte;
		Type.PinSubCategoryObject = ResolveBlueprintEnum(Path, Error);
		return Type.PinSubCategoryObject.IsValid();
	}
	static const TMap<FString, FName> References = {
		{TEXT("actor"), UEdGraphSchema_K2::PC_Object}, {TEXT("object"), UEdGraphSchema_K2::PC_Object},
		{TEXT("class"), UEdGraphSchema_K2::PC_Class}, {TEXT("softobject"), UEdGraphSchema_K2::PC_SoftObject},
		{TEXT("softclass"), UEdGraphSchema_K2::PC_SoftClass}, {TEXT("interface"), UEdGraphSchema_K2::PC_Interface}
	};
	const auto* Category = References.Find(Kind);
	if (!Category)
	{
		Error = TEXT("Unsupported or unresolved type: ") + Name;
		return false;
	}
	UClass* Class = ResolveBlueprintClass(Path, Error);
	if (!Class) return false;
	if (*Category == UEdGraphSchema_K2::PC_Interface && !Class->HasAnyClassFlags(CLASS_Interface))
	{
		Error = TEXT("Expected an interface: ") + Path;
		return false;
	}
	if (Kind == TEXT("actor") && !Class->IsChildOf(AActor::StaticClass()))
	{
		Error = TEXT("Expected Actor or an Actor subclass: ") + Path;
		return false;
	}
	Type.PinCategory = *Category;
	Type.PinSubCategoryObject = Class;
	return true;
}
}

UClass* ResolveBlueprintClass(const FString& ClassName, FString& OutError)
{
	if (ClassName.IsEmpty())
	{
		OutError = TEXT("empty_class_name");
		return nullptr;
	}

	// Full path form, e.g. "/Script/Engine.Actor" or "/Game/BP_Base.BP_Base_C".
	if (ClassName.StartsWith(TEXT("/")))
	{
		const FString ClassPath = TypeObjectPath(ClassName);
		UClass* Found = LoadObject<UClass>(nullptr, *ClassPath, nullptr, LOAD_NoWarn);
		if (Found)
		{
			return Found;
		}

		// A Blueprint's asset path and its CLASS path differ by a "_C" suffix, and nothing about
		// the asset path suggests that. Asked for "a variable of type BP_Item", the obvious thing to
		// write is the Blueprint's own path - which resolves to the Blueprint asset, not to a class,
		// and fails with class_not_found and no hint about what to do instead.
		//
		// This project already decided how to handle that shape of mistake, on pin names: accept the
		// near miss and report the correction, so the caller learns the real name rather than being
		// silently carried. Same treatment here.
		if (!ClassPath.StartsWith(TEXT("/Script/")) && !ClassPath.EndsWith(TEXT("_C")))
		{
			const FString WithSuffix = ClassPath + TEXT("_C");
			if (UClass* BlueprintClass = LoadObject<UClass>(nullptr, *WithSuffix, nullptr, LOAD_NoWarn))
			{
				UE_LOG(LogTemp, Verbose, TEXT("MCP: resolved '%s' as '%s'"), *ClassName, *WithSuffix);
				return BlueprintClass;
			}
		}

		OutError = FString::Printf(
			TEXT("class_not_found: %s. If this is a Blueprint, its CLASS path ends in _C ")
			TEXT("(the asset is %s, the class is %s_C) - that form is accepted here, so the asset ")
			TEXT("itself could not be loaded either."),
			*ClassName, *ClassName, *ClassName);
		return nullptr;
	}

	// Short name form ("Actor", "Pawn", "ActorComponent"). The EXACT name is tried first, and the
	// order is the whole point.
	//
	// It used to try "A" and then "U" before the bare name, which silently answered the wrong
	// question whenever some other class happened to be named "A" plus what was asked for. Found by
	// measuring, not by reading: describe_class("BP_Player_C") on a real project returned
	// ABP_Player_C - an AnimBlueprint, in a folder called "NotUsingIThink" - with its ancestry, its
	// isActor:false, and no indication it was not the class asked for. A model would have reasoned
	// from it and never known.
	//
	// The prefixes are not needed for native classes anyway: UClass::GetName() carries no prefix, so
	// AActor is found as "Actor". They stay as a fallback for a caller who writes the C++ spelling.
	static const TCHAR* Prefixes[] = { TEXT(""), TEXT("A"), TEXT("U") };
	for (const TCHAR* Prefix : Prefixes)
	{
		const FString Candidate = FString(Prefix) + ClassName;
		if (UClass* Found = FindFirstObject<UClass>(*Candidate, EFindFirstObjectOptions::None, ELogVerbosity::NoLogging))
		{
			return Found;
		}
	}

	// The C++ spelling: strip an Unreal prefix rather than add one.
	//
	// The comment above says the prefixes are a fallback "for a caller who writes the C++ spelling",
	// and adding a prefix is the opposite of what that needs. Somebody who has read a header has
	// `ACharacter`, `AAVSGameState`, `UUserWidget` - and every one of those failed, because
	// UClass::GetName() carries no prefix and the resolver only ever tried making the name longer.
	//
	// ACharacter failing is the sharp end of it. It is the most common class name in Unreal C++, it
	// is what every tutorial and every header writes, and it is what find_source now hands back after
	// resolving a Blueprint's parentClass - so the two tools disagreed about the same class.
	//
	// Safe because the EXACT name is tried first, several attempts ago. Stripping only runs when no
	// class is actually called `AFoo`, so there is no case where it can shadow a real one. The
	// uppercase check is what keeps it from mangling ordinary names: `ACharacter` is A + C, while
	// `Actor` is A + lowercase and is left alone.
	if (ClassName.Len() >= 3 && FChar::IsUpper(ClassName[1]))
	{
		const TCHAR Prefix = ClassName[0];
		if (Prefix == TEXT('A') || Prefix == TEXT('U') || Prefix == TEXT('F') || Prefix == TEXT('E')
			|| Prefix == TEXT('I') || Prefix == TEXT('S') || Prefix == TEXT('T'))
		{
			const FString Stripped = ClassName.Mid(1);
			if (UClass* Found = FindFirstObject<UClass>(*Stripped, EFindFirstObjectOptions::None, ELogVerbosity::NoLogging))
			{
				return Found;
			}
		}
	}

	// A Blueprint's generated class is its asset name plus "_C", and the name that appears in a
	// graph - "Cast To GM_Gameplay" - is the asset name. Trying the suffix here means the name a
	// caller actually has in hand resolves, rather than only the one the engine uses internally.
	if (!ClassName.EndsWith(TEXT("_C")))
	{
		const FString Generated = ClassName + TEXT("_C");
		if (UClass* Found = FindFirstObject<UClass>(*Generated, EFindFirstObjectOptions::None, ELogVerbosity::NoLogging))
		{
			return Found;
		}
	}

	OutError = FString::Printf(
		TEXT("class_not_found: %s (tried the short name, A/U prefixes, the C++ spelling with its prefix ")
		TEXT("removed, and the _C form a Blueprint class ")
		TEXT("uses; try a full path like /Script/Engine.%s or /Game/Folder/%s.%s_C)"),
		*ClassName, *ClassName, *ClassName, *ClassName);
	return nullptr;
}

/** Find a user-defined asset (struct or enum) by short name, using the asset registry. */
static UObject* FindUserDefinedAssetByName(UClass* AssetClass, const FString& Name)
{
	FAssetRegistryModule& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	TArray<FAssetData> Assets;
	Registry.Get().GetAssetsByClass(AssetClass->GetClassPathName(), Assets);
	for (const FAssetData& Asset : Assets)
	{
		if (Asset.AssetName.ToString().Equals(Name, ESearchCase::IgnoreCase))
		{
			return Asset.GetAsset();
		}
	}
	return nullptr;
}

UScriptStruct* ResolveBlueprintStruct(const FString& Name, FString& OutError)
{
	if (Name.StartsWith(TEXT("/")))
	{
		// Accept both "/Game/Data/S_Item" and "/Game/Data/S_Item.S_Item".
		FString Path = Name;
		if (!Path.Contains(TEXT(".")))
		{
			Path = FString::Printf(TEXT("%s.%s"), *Name, *FPackageName::GetShortName(Name));
		}
		if (UScriptStruct* Loaded = LoadObject<UScriptStruct>(nullptr, *Path))
		{
			return Loaded;
		}
	}
	else
	{
		// Engine structs first, then the project's own.
		for (const TCHAR* Prefix : { TEXT("/Script/CoreUObject."), TEXT("/Script/Engine.") })
		{
			if (UScriptStruct* Native = FindObject<UScriptStruct>(nullptr, *(FString(Prefix) + Name)))
			{
				return Native;
			}
		}
		if (UObject* Found = FindUserDefinedAssetByName(UUserDefinedStruct::StaticClass(), Name))
		{
			return Cast<UScriptStruct>(Found);
		}
	}

	OutError = FString::Printf(
		TEXT("struct_not_found: %s (pass a short asset name like S_ItemData, or a full path like ")
		TEXT("/Game/Data/S_ItemData. Create one with create_struct.)"), *Name);
	return nullptr;
}

UEnum* ResolveBlueprintEnum(const FString& Name, FString& OutError)
{
	if (Name.StartsWith(TEXT("/")))
	{
		FString Path = Name;
		if (!Path.Contains(TEXT(".")))
		{
			Path = FString::Printf(TEXT("%s.%s"), *Name, *FPackageName::GetShortName(Name));
		}
		if (UEnum* Loaded = LoadObject<UEnum>(nullptr, *Path))
		{
			return Loaded;
		}
	}
	else
	{
		if (UEnum* Native = FindObject<UEnum>(nullptr, *(FString(TEXT("/Script/Engine.")) + Name)))
		{
			return Native;
		}
		if (UObject* Found = FindUserDefinedAssetByName(UUserDefinedEnum::StaticClass(), Name))
		{
			return Cast<UEnum>(Found);
		}
	}

	OutError = FString::Printf(
		TEXT("enum_not_found: %s (pass a short asset name like E_WeaponType, or a full path like ")
		TEXT("/Game/Data/E_WeaponType. Create one with create_enum.)"), *Name);
	return nullptr;
}

bool ParseBlueprintPinType(const FString& Text, FEdGraphPinType& Type, FString& Error)
{
	Type = {};
	FString Descriptor = Text.TrimStartAndEnd();
	if (Descriptor.StartsWith(TEXT("map<")) && Descriptor.EndsWith(TEXT(">")))
	{
		const FString Inner = Descriptor.Mid(4, Descriptor.Len() - 5);
		FString Key, Value;
		if (Inner.Contains(TEXT("<")) || Inner.Contains(TEXT(">")) || Inner.Contains(TEXT("[]"))
			|| !Inner.Split(TEXT(","), &Key, &Value) || Value.Contains(TEXT(",")))
		{
			Error = TEXT("Expected map<key,value> with two non-container types");
			return false;
		}
		FEdGraphPinType ValueType;
		if (!ParseTerminal(Key, Type, Error) || !ParseTerminal(Value, ValueType, Error)) return false;
		if (!FBlueprintEditorUtils::HasGetTypeHash(Type))
		{
			Error = TEXT("Map key has no Blueprint hash: ") + Key.TrimStartAndEnd();
			return false;
		}
		Type.ContainerType = EPinContainerType::Map;
		Type.PinValueType = FEdGraphTerminalType::FromPinType(ValueType);
		return true;
	}

	EPinContainerType Container = EPinContainerType::None;
	if (Descriptor.RemoveFromEnd(TEXT("[]"))) Container = EPinContainerType::Array;
	else if (Descriptor.RemoveFromEnd(TEXT("<set>"))) Container = EPinContainerType::Set;
	if (!ParseTerminal(Descriptor, Type, Error)) return false;
	if (Container == EPinContainerType::Set && !FBlueprintEditorUtils::HasGetTypeHash(Type))
	{
		Error = TEXT("Set element has no Blueprint hash: ") + Descriptor.TrimStartAndEnd();
		return false;
	}
	Type.ContainerType = Container;
	return true;
}
}
