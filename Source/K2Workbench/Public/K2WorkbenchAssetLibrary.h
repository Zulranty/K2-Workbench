#pragma once

#include "Kismet/BlueprintFunctionLibrary.h"
#include "K2WorkbenchAssetLibrary.generated.h"

class UBlueprint;

struct FK2BlueprintPatchRequest
{
	UBlueprint* Blueprint;
	FString PatchJson;
	FString Revision;
};

/** Entry point shared by the live editor and the Python commandlet. */
UCLASS()
class K2WORKBENCH_API UK2WorkbenchAssetLibrary : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	static FString ExecuteBlueprintPatches(TConstArrayView<FK2BlueprintPatchRequest> Requests, bool bSave, double Deadline,
		bool bVerifySavedGraphs, bool bFocusSavedPins, bool bSkipUnchanged, const FString& PhaseFile = {});
	static FString ExecuteVerifiedSave(UBlueprint* Blueprint, double Deadline, const FString& PhaseFile);

	UFUNCTION(BlueprintCallable, Category = "Rust UAsset")
	static int32 ProtocolVersion();

	UFUNCTION(BlueprintCallable, Category = "Rust UAsset")
	static FString ExecuteBlueprintPatch(UBlueprint* Blueprint, const FString& PatchJson, const FString& ExpectedRevision,
		bool bSave, double Deadline, const FString& PhaseFile, bool bCaptureSavedGraphs = true, bool bFocusSavedPins = false);

	UFUNCTION(BlueprintCallable, Category = "Rust UAsset")
	static FString CompileBlueprintAsset(UBlueprint* Blueprint, bool bSave, double Deadline);

	UFUNCTION(BlueprintCallable, Category = "Rust UAsset")
	static FString DescribeNodeActions(UBlueprint* Blueprint, const FString& GraphAddress, const FString& Query,
		const FString& PinAddress, int32 Limit);

	UFUNCTION(BlueprintCallable, Category = "Rust UAsset")
	static FString ApplyBlueprintPatch(UBlueprint* Blueprint, const FString& PatchJson, bool bSave, double Deadline,
		bool bKeepGraphAliases = false, bool bVerifySavedGraphs = false);
};
