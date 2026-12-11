#include "MCPCommandHandler.h"

#include "MCPResponse.h"

#include "Blueprint/UserWidget.h"
#include "Dom/JsonObject.h"
#include "Engine/TextureRenderTarget2D.h"
#include "HAL/FileManager.h"
#include "ImageUtils.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "PreviewScene.h"
#include "RHI.h"
#include "RenderingThread.h"
#include "Slate/WidgetRenderer.h"
#include "WidgetBlueprint.h"
#include "WidgetBlueprintEditorUtils.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SDPIScaler.h"

TSharedRef<FJsonObject> FMCPCommandHandler::HandleWidgetPreview(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Error;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path))
	{
		return MCPResponse::Error(TEXT("missing_param: path"));
	}
	TArray<FIntPoint> Sizes;
	const TArray<TSharedPtr<FJsonValue>>* Items = nullptr;
	if (Params->HasField(TEXT("sizes")))
	{
		if (!Params->TryGetArrayField(TEXT("sizes"), Items) || Items->IsEmpty() || Items->Num() > 4)
		{
			return MCPResponse::Error(TEXT("invalid_sizes: provide 1 to 4 sizes"));
		}
		for (const auto& Item : *Items)
		{
			const TSharedPtr<FJsonObject>* Object = nullptr;
			double Width = 0, Height = 0;
			if (!Item->TryGetObject(Object) || !(*Object)->TryGetNumberField(TEXT("width"), Width)
				|| !(*Object)->TryGetNumberField(TEXT("height"), Height)
				|| !FMath::IsFinite(Width) || !FMath::IsFinite(Height)
				|| Width < 32 || Height < 32 || Width > 4096 || Height > 4096
				|| Width != FMath::FloorToDouble(Width) || Height != FMath::FloorToDouble(Height))
			{
				return MCPResponse::Error(TEXT("invalid_sizes: each width and height must be an integer from 32 to 4096"));
			}
			Sizes.Emplace(static_cast<int32>(Width), static_cast<int32>(Height));
		}
	}
	else
	{
		Sizes.Emplace(1280, 720);
	}
	if (!FApp::CanEverRender() || GUsingNullRHI)
	{
		return MCPResponse::Error(TEXT("designer_render_unavailable: start Unreal Editor with rendering enabled"));
	}
	auto* Blueprint = LoadWidgetBlueprint(Path, Error);
	if (!Blueprint)
	{
		return MCPResponse::Error(Error);
	}
	if (!Blueprint->GeneratedClass || !Blueprint->GeneratedClass->IsChildOf<UUserWidget>() || Blueprint->bBeingCompiled)
	{
		return MCPResponse::Error(TEXT("designer_preview_unavailable: compile the Widget Blueprint first"));
	}
	FPreviewScene Scene(FPreviewScene::ConstructionValues().SetEditor(true).SetCreatePhysicsScene(false).SetTransactional(false));
	auto* Preview = FWidgetBlueprintEditorUtils::CreateUserWidgetFromBlueprint(
		Scene.GetWorld(), Blueprint, { EWidgetDesignFlags::Designing });
	if (!Preview)
	{
		return MCPResponse::Error(TEXT("designer_preview_failed: could not initialize the preview widget"));
	}
	ON_SCOPE_EXIT { FWidgetBlueprintEditorUtils::DestroyUserWidget(Preview); };
	if (!Preview->GetRootWidget())
	{
		return MCPResponse::Error(TEXT("designer_preview_failed: the Designer has no root widget"));
	}
	const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("K2Workbench/WidgetPreviews")));
	if (!IFileManager::Get().MakeDirectory(*Directory, true))
	{
		return MCPResponse::Error(TEXT("designer_preview_failed: could not create the previews directory"));
	}
	auto* Renderer = new FWidgetRenderer(true);
	ON_SCOPE_EXIT { BeginCleanup(Renderer); };
	const auto SlateWidget = Preview->TakeWidget();
	const FString Id = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	TArray<TSharedPtr<FJsonValue>> Files;
	for (const FIntPoint& Size : Sizes)
	{
		const FVector2D Resolution(Size.X, Size.Y);
		SlateWidget->SlatePrepass(1.0f);
		const auto [Area, LogicalSize] = FWidgetBlueprintEditorUtils::GetWidgetPreviewAreaAndSize(
			Preview, SlateWidget->GetDesiredSize(), Resolution, Preview->DesignSizeMode, {});
		const float Dpi = FWidgetBlueprintEditorUtils::GetWidgetPreviewDPIScale(Preview, Resolution);
		const TSharedRef<SWidget> Surface =
			SNew(SBox)
			.WidthOverride(Area.X)
			.HeightOverride(Area.Y)
			.HAlign(HAlign_Left)
			.VAlign(VAlign_Top)
			.Clipping(EWidgetClipping::ClipToBounds)
			[
				SNew(SDPIScaler)
				.DPIScale(Dpi)
				[
					SNew(SBox)
					.WidthOverride(LogicalSize.X)
					.HeightOverride(LogicalSize.Y)
					[SlateWidget]
				]
			];
		auto* Target = Renderer->DrawWidget(Surface, Resolution);
		FlushRenderingCommands();
		TArray<FColor> Pixels;
		if (!Target || !Target->GameThread_GetRenderTargetResource()->ReadPixels(Pixels)
			|| Pixels.Num() != Size.X * Size.Y)
		{
			return MCPResponse::Error(TEXT("designer_preview_failed: could not read the render target"));
		}
		TArray64<uint8> Png;
		FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, Png);
		const FString File = FPaths::Combine(Directory,
			FString::Printf(TEXT("%s-%d-%d.png"), *Id, Size.X, Size.Y));
		if (Png.IsEmpty() || !FFileHelper::SaveArrayToFile(Png, *File))
		{
			return MCPResponse::Error(TEXT("designer_preview_failed: could not write the PNG"));
		}
		const auto Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("path"), File);
		Entry->SetNumberField(TEXT("width"), Size.X);
		Entry->SetNumberField(TEXT("height"), Size.Y);
		Files.Add(MakeShared<FJsonValueObject>(Entry));
	}
	const auto Result = MakeShared<FJsonObject>();
	Result->SetArrayField(TEXT("images"), MoveTemp(Files));
	return MCPResponse::Ok(Result);
}
