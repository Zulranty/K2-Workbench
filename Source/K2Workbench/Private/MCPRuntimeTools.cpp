#include "MCPCommandHandler.h"
#include "MCPResponse.h"

#include "Blueprint/UserWidget.h"
#include "Components/ActorComponent.h"
#include "Editor.h"
#include "Engine/Texture2D.h"
#include "EngineUtils.h"
#include "Exporters/Exporter.h"
#include "Exporters/TextureExporterPNG.h"
#include "FunctionalTestingModule.h"
#include "GameFramework/PlayerController.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

extern bool MCPActorClassMatches(const AActor* Actor, const FString& Wanted);

namespace
{
struct FRuntimeQuery
{
	FString Name;
	FString Class;
	FString Component;
	TArray<FString> Fields;
	bool bComponents = false;

	bool Matches(const UObject& Object) const
	{
		return (Name.IsEmpty() || Object.GetName().Equals(Name, ESearchCase::IgnoreCase))
			&& (Class.IsEmpty() || (Class.StartsWith(TEXT("/"))
				? Object.GetClass()->GetPathName().Equals(Class, ESearchCase::IgnoreCase)
				: Object.GetClass()->GetName().Equals(Class, ESearchCase::IgnoreCase)));
	}
};

bool ParseQuery(const FJsonObject& Params, const TCHAR* Key, FRuntimeQuery& Query)
{
	if (!Params.HasField(Key)) return true;
	const TSharedPtr<FJsonObject>* Object = nullptr;
	if (!Params.TryGetObjectField(Key, Object)) return false;
	(*Object)->TryGetStringField(TEXT("name"), Query.Name);
	(*Object)->TryGetStringField(TEXT("class"), Query.Class);
	(*Object)->TryGetStringField(TEXT("component"), Query.Component);
	(*Object)->TryGetBoolField(TEXT("components"), Query.bComponents);
	if ((*Object)->HasField(TEXT("fields")) && !(*Object)->TryGetStringArrayField(TEXT("fields"), Query.Fields))
	{
		return false;
	}
	return Query.Fields.Num() <= 16;
}

TSharedPtr<FJsonValue> ReadScalar(const UObject& Object, const FString& Path)
{
	TArray<FString> Segments;
	Path.ParseIntoArray(Segments, TEXT("."), false);
	const UStruct* Type = Object.GetClass();
	const void* Container = &Object;
	if (Segments.IsEmpty() || Segments.Num() > 5) return MakeShared<FJsonValueNull>();
	for (int32 Index = 0; Index < Segments.Num(); ++Index)
	{
		const FProperty* Property = FindFProperty<FProperty>(Type, FName(*Segments[Index], FNAME_Find));
		if (!Property || Property->ArrayDim != 1) break;
		const void* Value = Property->ContainerPtrToValuePtr<void>(Container);
		if (Index + 1 < Segments.Num())
		{
			const FStructProperty* Struct = CastField<FStructProperty>(Property);
			if (!Struct) break;
			Type = Struct->Struct;
			Container = Value;
			continue;
		}
		if (const FBoolProperty* Bool = CastField<FBoolProperty>(Property))
			return MakeShared<FJsonValueBoolean>(Bool->GetPropertyValue(Value));
		if (const FEnumProperty* Enum = CastField<FEnumProperty>(Property))
			return MakeShared<FJsonValueString>(Enum->GetEnum()->GetNameStringByValue(Enum->GetUnderlyingProperty()->GetSignedIntPropertyValue(Value)));
		if (const FNumericProperty* Number = CastField<FNumericProperty>(Property))
		{
			if (Number->IsInteger())
			{
				const FByteProperty* Byte = CastField<FByteProperty>(Number);
				if (Byte && Byte->Enum)
					return MakeShared<FJsonValueString>(Byte->Enum->GetNameStringByValue(Byte->GetPropertyValue(Value)));
				return MakeShared<FJsonValueNumberString>(Number->GetNumericPropertyValueToString(Value));
			}
			const double Raw = Number->GetFloatingPointPropertyValue(Value);
			if (FMath::IsFinite(Raw)) return MakeShared<FJsonValueNumber>(Raw);
		}
		if (const FNameProperty* Name = CastField<FNameProperty>(Property))
			return MakeShared<FJsonValueString>(Name->GetPropertyValue(Value).ToString());
		if (const FStrProperty* String = CastField<FStrProperty>(Property))
			return MakeShared<FJsonValueString>(String->GetPropertyValue(Value).Left(512));
		if (const FTextProperty* Text = CastField<FTextProperty>(Property))
			return MakeShared<FJsonValueString>(Text->GetPropertyValue(Value).ToString().Left(512));
		break;
	}
	return MakeShared<FJsonValueNull>();
}

TSharedRef<FJsonObject> Describe(const UObject& Object, const FRuntimeQuery& Query, const UObject* FieldOwner)
{
	const auto Row = MakeShared<FJsonObject>();
	Row->SetStringField(TEXT("name"), Object.GetName());
	Row->SetStringField(TEXT("class"), Object.GetClass()->GetName());
	if (FieldOwner && FieldOwner != &Object) Row->SetStringField(TEXT("component"), FieldOwner->GetName());
	if (FieldOwner && !Query.Fields.IsEmpty())
	{
		const auto Fields = MakeShared<FJsonObject>();
		for (const FString& Path : Query.Fields) Fields->SetField(Path, ReadScalar(*FieldOwner, Path));
		Row->SetObjectField(TEXT("fields"), Fields);
	}
	return Row;
}

UWorld* ProbeWorld(const FString& Wanted)
{
	if (Wanted.IsEmpty() || Wanted.Equals(TEXT("Authority"), ESearchCase::IgnoreCase))
	{
		// Prefer the authoritative world, even if the primary PIE context is a client.
		for (const FWorldContext& Context : GEngine->GetWorldContexts())
			if (Context.WorldType == EWorldType::PIE && Context.World() && Context.World()->GetNetMode() != NM_Client)
				return Context.World();
		if (Wanted.IsEmpty()) return GEditor->PlayWorld;
		return nullptr;
	}
	for (const FWorldContext& Context : GEngine->GetWorldContexts())
	{
		if (Context.WorldType == EWorldType::PIE && Context.World() && Context.World()->GetNetMode() == NM_Client
			&& Wanted.Equals(FString::Printf(TEXT("Client%d"), FMath::Max(0, Context.PIEInstance - 1)), ESearchCase::IgnoreCase))
			return Context.World();
	}
	return nullptr;
}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleRuntimeProbe(const TSharedPtr<FJsonObject>& Params)
{
	FRuntimeQuery ActorQuery, WidgetQuery;
	if (!Params || !ParseQuery(*Params, TEXT("actor"), ActorQuery) || !ParseQuery(*Params, TEXT("widget"), WidgetQuery))
		return MCPResponse::Fail(MakeShared<FJsonObject>(), TEXT("invalid_probe"), TEXT("Use objects with up to 16 fields."));
	const bool bActors = Params->HasField(TEXT("actor"));
	const bool bWidgets = Params->HasField(TEXT("widget"));
	FString Role;
	Params->TryGetStringField(TEXT("role"), Role);
	bool bRequirePawn = false;
	Params->TryGetBoolField(TEXT("pawn"), bRequirePawn);
	int32 Limit = 1;
	Params->TryGetNumberField(TEXT("limit"), Limit);
	Limit = FMath::Clamp(Limit, 1, 100);
	UWorld* World = GEngine && GEditor ? ProbeWorld(Role) : nullptr;
	const auto Result = MakeShared<FJsonObject>();
	const bool bRunning = World && World->HasBegunPlay();
	Result->SetBoolField(TEXT("running"), bRunning);
	bool bReady = bRunning;
	if (bRunning)
	{
		if (bRequirePawn)
		{
			const APlayerController* Controller = World->GetFirstPlayerController();
			bReady = Controller && Controller->GetPawn();
			Result->SetBoolField(TEXT("pawn"), bReady);
		}
		if (bActors)
		{
			TArray<TSharedPtr<FJsonValue>> Matches;
			for (TActorIterator<AActor> It(World); It && Matches.Num() < Limit; ++It)
			{
				if ((!ActorQuery.Name.IsEmpty() && !It->GetName().Equals(ActorQuery.Name, ESearchCase::IgnoreCase)
					&& !It->GetActorLabel().Equals(ActorQuery.Name, ESearchCase::IgnoreCase))
					|| (!ActorQuery.Class.IsEmpty() && !MCPActorClassMatches(*It, ActorQuery.Class))) continue;
				const UObject* Owner = *It;
				if (!ActorQuery.Component.IsEmpty())
				{
					Owner = nullptr;
					for (const UActorComponent* Component : It->GetComponents())
					{
						if (Component && (Component->GetName().Equals(ActorQuery.Component, ESearchCase::IgnoreCase)
							|| Component->GetClass()->GetName().Equals(ActorQuery.Component, ESearchCase::IgnoreCase)))
						{
							Owner = Component;
							break;
						}
					}
				}
				if (Owner)
				{
					const auto Row = Describe(**It, ActorQuery, Owner);
					if (ActorQuery.bComponents)
					{
						TArray<TSharedPtr<FJsonValue>> Components;
						for (const UActorComponent* Component : It->GetComponents())
						{
							if (!Component) continue;
							TArray<TSharedPtr<FJsonValue>> Pair = {
								MakeShared<FJsonValueString>(Component->GetName()),
								MakeShared<FJsonValueString>(Component->GetClass()->GetName())
							};
							Components.Add(MakeShared<FJsonValueArray>(MoveTemp(Pair)));
						}
						Row->SetArrayField(TEXT("components"), MoveTemp(Components));
					}
					Matches.Add(MakeShared<FJsonValueObject>(Row));
				}
			}
			bReady &= !Matches.IsEmpty();
			Result->SetArrayField(TEXT("actors"), MoveTemp(Matches));
		}
		if (bWidgets)
		{
			TArray<TSharedPtr<FJsonValue>> Matches;
			for (TObjectIterator<UUserWidget> It; It && Matches.Num() < Limit; ++It)
			{
				if (It->GetWorld() != World || !It->IsInViewport() || !WidgetQuery.Matches(**It)) continue;
				const auto Row = Describe(**It, WidgetQuery, *It);
				Row->SetBoolField(TEXT("visible"), It->IsVisible());
				Row->SetNumberField(TEXT("opacity"), It->GetRenderOpacity());
				Matches.Add(MakeShared<FJsonValueObject>(Row));
			}
			bReady &= !Matches.IsEmpty();
			Result->SetArrayField(TEXT("widgets"), MoveTemp(Matches));
		}
	}
	Result->SetBoolField(TEXT("ready"), bReady);
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleFunctionalTests(const TSharedPtr<FJsonObject>& Params)
{
	const auto Result = MakeShared<FJsonObject>();
	UWorld* World = nullptr;
	if (GEngine)
	{
		for (const FWorldContext& Context : GEngine->GetWorldContexts())
		{
			if (Context.WorldType != EWorldType::PIE || !Context.World()) continue;
			// The engine's ftest command picks a global play world, so starting with several worlds
			// can run a different instance than the one the caller intended.
			if (World) return MCPResponse::Fail(Result, TEXT("ambiguous_pie"), TEXT("Functional tests require one PIE world."));
			World = Context.World();
		}
	}
	if (!World || !World->HasBegunPlay())
		return MCPResponse::Fail(Result, TEXT("pie_required"), TEXT("Start authority PIE first."));
	auto& Tests = IFunctionalTestingModule::Get();
	FString Action;
	bool bDetails = false;
	if (Params)
	{
		Params->TryGetStringField(TEXT("action"), Action);
		Params->TryGetBoolField(TEXT("details"), bDetails);
	}
	TArray<AFunctionalTest*> Enabled;
	TArray<TSharedPtr<FJsonValue>> Rows;
	for (TActorIterator<AFunctionalTest> It(World); It; ++It)
	{
		if (It->IsEnabledInWorld(World)) Enabled.Add(*It);
	}
	if (Action == TEXT("start"))
	{
		if (Tests.IsRunning() || Tests.IsActivationPending())
			return MCPResponse::Fail(Result, TEXT("functional_tests_busy"), TEXT("A functional test run is active."));
		if (Enabled.IsEmpty()) return MCPResponse::Fail(Result, TEXT("no_functional_tests"), TEXT("The PIE level has no enabled functional tests."));
		if (!GEngine->Exec(World, TEXT("ftest start")))
			return MCPResponse::Fail(Result, TEXT("functional_start_failed"), TEXT("Unreal did not handle ftest start."));
		Result->SetBoolField(TEXT("started"), true);
	}
	else if (!Action.IsEmpty() && Action != TEXT("status"))
		return MCPResponse::Fail(Result, TEXT("invalid_action"), TEXT("Use start or status."));
	Result->SetBoolField(TEXT("running"), Tests.IsRunning() || Tests.IsActivationPending());
	Result->SetBoolField(TEXT("finished"), Tests.IsFinished());
	int32 Passed = 0, Failed = 0;
	for (const AFunctionalTest* Test : Enabled)
	{
		const bool bPassed = Test->Result == EFunctionalTestResult::Succeeded;
		const bool bFailed = Test->Result == EFunctionalTestResult::Failed || Test->Result == EFunctionalTestResult::Error;
		Passed += bPassed;
		Failed += bFailed;
		if (bDetails || bFailed)
		{
			const auto Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("name"), Test->GetName());
			Row->SetStringField(TEXT("result"), StaticEnum<EFunctionalTestResult>()->GetNameStringByValue(static_cast<int64>(Test->Result)));
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
	}
	Result->SetNumberField(TEXT("passed"), Passed);
	Result->SetNumberField(TEXT("failed"), Failed);
	if (!Rows.IsEmpty()) Result->SetArrayField(TEXT("tests"), MoveTemp(Rows));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleFunctionalTestStatus(const TSharedPtr<FJsonObject>& Params)
{
	bool bDetails = false;
	if (Params) Params->TryGetBoolField(TEXT("details"), bDetails);
	const auto Status = MakeShared<FJsonObject>();
	Status->SetBoolField(TEXT("details"), bDetails);
	return HandleFunctionalTests(Status);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleTexturePng(const TSharedPtr<FJsonObject>& Params)
{
	FString Path;
	if (Params) Params->TryGetStringField(TEXT("asset"), Path);
	const auto Result = MakeShared<FJsonObject>();
	UTexture2D* Texture = Path.IsEmpty() ? nullptr : LoadObject<UTexture2D>(nullptr, *Path);
	if (!Texture || !Texture->Source.IsValid())
		return MCPResponse::Fail(Result, TEXT("texture_source_unavailable"), TEXT("Use a Texture2D object path with editor source data."));
	const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("MCPScreenshots"));
	IFileManager::Get().MakeDirectory(*Directory, true);
	const FString File = Directory / (FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".png"));
	UTextureExporterPNG* Exporter = NewObject<UTextureExporterPNG>();
	if (UExporter::ExportToFile(Texture, Exporter, *File, false) != 1 || IFileManager::Get().FileSize(*File) <= 0)
	{
		IFileManager::Get().Delete(*File);
		return MCPResponse::Fail(Result, TEXT("png_export_failed"), TEXT("Unreal could not export the texture."));
	}
	Result->SetStringField(TEXT("path"), File);
	return MCPResponse::Ok(Result);
}
