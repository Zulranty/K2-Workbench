#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class UBlueprint;
struct FBPVariableDescription;

namespace MCPVariableDetails
{
	/** Validated edits can be applied to a newly added member without replacing engine defaults. */
	struct FEdits
	{
		TMap<FString, FString> Values;

		bool Parse(const FJsonObject& Params, UBlueprint& Blueprint, const FBPVariableDescription& Variable, FString& Error);
		bool Add(const FString& Field, FString& Value, UBlueprint& Blueprint, const FBPVariableDescription& Variable, FString& Error);
		bool Apply(UBlueprint& Blueprint, int32 Index) const;
	};

	void Describe(const FBPVariableDescription& Variable, FJsonObject& Out);
	FString ReplicationMode(const FBPVariableDescription& Variable);
}
