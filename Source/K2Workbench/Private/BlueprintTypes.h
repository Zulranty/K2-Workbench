#pragma once

#include "CoreMinimal.h"

struct FEdGraphPinType;
class UClass;
class UEnum;
class UScriptStruct;

namespace RustUAsset
{
UClass* ResolveBlueprintClass(const FString& Name, FString& Error);
UScriptStruct* ResolveBlueprintStruct(const FString& Name, FString& Error);
UEnum* ResolveBlueprintEnum(const FString& Name, FString& Error);
bool ParseBlueprintPinType(const FString& Text, FEdGraphPinType& Type, FString& Error);
}
