#include "MCPCommandHandler.h"

#include "Engine/Blueprint.h"
#include "HAL/FileManager.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "K2WorkbenchAssetLibrary.h"
#include "MCPResponse.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
TSharedRef<FJsonObject> AssetCommandError(const FString& Code, const FString& Detail)
{
	return MCPResponse::Fail(MakeShared<FJsonObject>(), Code, Detail);
}

bool PublishReceipt(const FString& File, const FString& Value)
{
	const FString Temp = File + TEXT(".tmp");
	return FFileHelper::SaveStringToFile(Value, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)
		&& IFileManager::Get().Move(*File, *Temp, true, false, false, true);
}

bool IsMcpOperationId(const FString& Id)
{
	if (!Id.StartsWith(TEXT("mcp-"), ESearchCase::CaseSensitive) || Id.Len() <= 4 || Id.Len() > 80)
	{
		return false;
	}
	for (const TCHAR Char : Id)
	{
		if (!((Char >= '0' && Char <= '9') || (Char >= 'a' && Char <= 'z') || (Char >= 'A' && Char <= 'Z')
			|| Char == '_' || Char == '-'))
		{
			return false;
		}
	}
	return true;
}

TSharedPtr<FJsonObject> BeginAssetReceipt(const FString& Id, const TSharedRef<FJsonObject>& Identity, FString& Directory)
{
	Directory = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir()
		/ TEXT("K2WorkbenchAsset/requests") / (TEXT("request-") + Id));
	FString IdentityJson;
	FJsonSerializer::Serialize(Identity, TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&IdentityJson));
	const FString IdentityFile = Directory / TEXT("identity.json");
	auto& Files = IFileManager::Get();
	if (Files.DirectoryExists(*Directory))
	{
		FString Previous;
		if (!FFileHelper::LoadFileToString(Previous, *IdentityFile) || Previous != IdentityJson)
		{
			return AssetCommandError(TEXT("operation_id_conflict"), TEXT("This operation ID already belongs to another request."));
		}
		const auto Replay = MakeShared<FJsonObject>();
		Replay->SetStringField(TEXT("request_id"), Id);
		Replay->SetBoolField(TEXT("replay"), true);
		return MCPResponse::Ok(Replay);
	}
	if (!Files.MakeDirectory(*Directory, true) || !PublishReceipt(IdentityFile, IdentityJson)
		|| !PublishReceipt(Directory / TEXT("phase"), TEXT("apply")))
	{
		return AssetCommandError(TEXT("receipt_write_failed"), TEXT("Could not record the operation before applying it."));
	}
	return {};
}

TSharedRef<FJsonObject> ForwardAssetReport(const FString& Json, const FString& Directory = {}, const FString& Id = {})
{
	TSharedPtr<FJsonObject> Report;
	bool bSuccess = false;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Report) || !Report.IsValid()
		|| !Report->TryGetBoolField(TEXT("success"), bSuccess))
	{
		return AssetCommandError(TEXT("invalid_asset_report"), TEXT("The editor did not return a valid result."));
	}
	if (!Directory.IsEmpty())
	{
		Report->SetStringField(TEXT("request_id"), Id);
		FString Receipt;
		const bool bPublished = FJsonSerializer::Serialize(Report.ToSharedRef(),
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Receipt))
			&& PublishReceipt(Directory / TEXT("response.json"), Receipt);
		Report->RemoveField(TEXT("saved_graphs"));
		if (!bPublished)
		{
			return MCPResponse::Fail(Report.ToSharedRef(), TEXT("receipt_write_failed"), TEXT("Could not publish the operation result. Check the same operation ID before retrying."));
		}
	}
	if (!bSuccess)
	{
		FString Error;
		Report->TryGetStringField(TEXT("error"), Error);
		return MCPResponse::Fail(Report.ToSharedRef(), TEXT("blueprint_operation_failed"), Error);
	}
	return MCPResponse::Ok(Report.ToSharedRef());
}

TSharedRef<FJsonObject> ReportMissingBlueprint(const FString& LoadError, const FString& Directory, const FString& Id)
{
	const auto Error = MakeShared<FJsonObject>();
	Error->SetBoolField(TEXT("success"), false);
	Error->SetStringField(TEXT("phase"), TEXT("prepare"));
	Error->SetStringField(TEXT("error"), LoadError);
	FString Json;
	FJsonSerializer::Serialize(Error, TJsonWriterFactory<>::Create(&Json));
	return ForwardAssetReport(Json, Directory, Id);
}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleAssetVerifiedSave(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Id;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) || Path.IsEmpty())
	{
		return AssetCommandError(TEXT("missing_param"), TEXT("Provide the Blueprint path."));
	}
	if (!Params->TryGetStringField(TEXT("operationId"), Id) || !IsMcpOperationId(Id))
	{
		return AssetCommandError(TEXT("invalid_operation_id"), TEXT("Verified saves require a valid mcp- operation ID."));
	}
	if (IsInsideBatch())
	{
		return AssetCommandError(TEXT("save_inside_batch"), TEXT("Run a verified save on its own."));
	}
	const auto Identity = MakeShared<FJsonObject>();
	Identity->SetStringField(TEXT("kind"), TEXT("mcp_save"));
	Identity->SetStringField(TEXT("path"), Path);
	FString Directory;
	if (const auto Existing = BeginAssetReceipt(Id, Identity, Directory))
	{
		return Existing.ToSharedRef();
	}
	FString LoadError;
	auto* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return ReportMissingBlueprint(LoadError, Directory, Id);
	}
	return ForwardAssetReport(UK2WorkbenchAssetLibrary::ExecuteVerifiedSave(Blueprint,
		static_cast<double>(FDateTime::UtcNow().ToUnixTimestamp()) + 150.0, Directory / TEXT("phase")), Directory, Id);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleAssetBlueprintPatch(const TSharedPtr<FJsonObject>& Params)
{
	if (!Params.IsValid())
	{
		return AssetCommandError(TEXT("invalid_patch_request"), TEXT("Provide a Blueprint path under /Game and a JSON patch."));
	}
	if (IsInsideBatch())
	{
		return AssetCommandError(TEXT("patch_inside_batch"), TEXT("Run the patch on its own. It manages compilation, rollback and saving."));
	}

	TArray<TSharedPtr<FJsonValue>> Single;
	const TArray<TSharedPtr<FJsonValue>>* Items = &Single;
	if (Params->HasField(TEXT("assets")))
	{
		if (Params->HasField(TEXT("path")) || Params->HasField(TEXT("patch")) || Params->HasField(TEXT("revision"))
			|| !Params->TryGetArrayField(TEXT("assets"), Items) || Items->IsEmpty())
		{
			return AssetCommandError(TEXT("invalid_patch_request"), TEXT("Provide one path and patch or a non-empty assets list."));
		}
	}
	else
	{
		Single.Add(MakeShared<FJsonValueObject>(Params));
	}

	TArray<FK2BlueprintPatchRequest> Requests;
	TArray<FString> Paths;
	for (const auto& Value : *Items)
	{
		const TSharedPtr<FJsonObject>* Item;
		FString Path;
		FK2BlueprintPatchRequest& Request = Requests.AddDefaulted_GetRef();
		if (!Value->TryGetObject(Item) || !(*Item)->TryGetStringField(TEXT("path"), Path) || !Path.StartsWith(TEXT("/Game/"))
			|| !(*Item)->TryGetStringField(TEXT("patch"), Request.PatchJson) || Request.PatchJson.IsEmpty())
		{
			return AssetCommandError(TEXT("invalid_patch_request"), TEXT("Provide a Blueprint path under /Game and a JSON patch for each asset."));
		}
		(*Item)->TryGetStringField(TEXT("revision"), Request.Revision);
		Paths.Add(MoveTemp(Path));
	}

	bool bSave = false;
	Params->TryGetBoolField(TEXT("save"), bSave);
	bool bVerifySaved = false;
	Params->TryGetBoolField(TEXT("verifySaved"), bVerifySaved);
	bool bFocusSavedPins = false;
	Params->TryGetBoolField(TEXT("focusSavedPins"), bFocusSavedPins);
	bool bSkipUnchanged = false;
	Params->TryGetBoolField(TEXT("skipUnchanged"), bSkipUnchanged);

	FString OperationId, Directory;
	if (Params->TryGetStringField(TEXT("operationId"), OperationId))
	{
		if (!bSave || !bVerifySaved || !IsMcpOperationId(OperationId))
		{
			return AssetCommandError(TEXT("invalid_operation_id"), TEXT("A saved operation needs a valid mcp- operation ID."));
		}
		const auto Identity = MakeShared<FJsonObject>();
		Identity->SetStringField(TEXT("kind"), TEXT("mcp_patch"));
		Identity->SetArrayField(TEXT("assets"), *Items);
		// Limit a single-asset identity to the mutation inputs, excluding the transport fields.
		if (Items == &Single)
		{
			const auto Item = MakeShared<FJsonObject>();
			Item->SetStringField(TEXT("path"), Paths[0]);
			Item->SetStringField(TEXT("patch"), Requests[0].PatchJson);
			Item->SetStringField(TEXT("revision"), Requests[0].Revision);
			Identity->SetArrayField(TEXT("assets"), {MakeShared<FJsonValueObject>(Item)});
		}
		Identity->SetBoolField(TEXT("focusSavedPins"), bFocusSavedPins);
		Identity->SetBoolField(TEXT("skipUnchanged"), bSkipUnchanged);
		if (const auto Existing = BeginAssetReceipt(OperationId, Identity, Directory))
		{
			return Existing.ToSharedRef();
		}
	}

	for (int32 Index = 0; Index < Requests.Num(); ++Index)
	{
		FString LoadError;
		Requests[Index].Blueprint = LoadBlueprintByPath(Paths[Index], LoadError);
		if (!Requests[Index].Blueprint)
		{
			if (Directory.IsEmpty())
			{
				return AssetCommandError(TEXT("blueprint_not_found"), LoadError);
			}
			return ReportMissingBlueprint(LoadError, Directory, OperationId);
		}
	}
	return ForwardAssetReport(UK2WorkbenchAssetLibrary::ExecuteBlueprintPatches(Requests, bSave,
		static_cast<double>(FDateTime::UtcNow().ToUnixTimestamp()) + 150.0, bVerifySaved, bFocusSavedPins, bSkipUnchanged,
		Directory.IsEmpty() ? FString() : Directory / TEXT("phase")), Directory, OperationId);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleAssetNodeActions(const TSharedPtr<FJsonObject>& Params)
{
	FString Path;
	FString Graph;
	FString Query;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path)
		|| !Params->TryGetStringField(TEXT("graph"), Graph) || Graph.IsEmpty()
		|| !Params->TryGetStringField(TEXT("query"), Query) || Query.IsEmpty())
	{
		return AssetCommandError(TEXT("invalid_action_query"), TEXT("Provide a Blueprint path, graph and search query."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return AssetCommandError(TEXT("blueprint_not_found"), LoadError);
	}

	FString Pin;
	Params->TryGetStringField(TEXT("pin"), Pin);
	int32 Limit = 10;
	Params->TryGetNumberField(TEXT("limit"), Limit);
	return ForwardAssetReport(UK2WorkbenchAssetLibrary::DescribeNodeActions(Blueprint, Graph, Query, Pin, Limit));
}
