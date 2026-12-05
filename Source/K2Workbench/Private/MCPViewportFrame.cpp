#include "MCPCommandHandler.h"

#include "Dom/JsonValue.h"
#include "Editor.h"
#include "Engine/GameInstance.h"
#include "Engine/GameViewportClient.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/FileManager.h"
#include "ImageUtils.h"
#include "Layout/WidgetPath.h"
#include "MCPResponse.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Slate/SceneViewport.h"
#include "Widgets/SViewport.h"

namespace
{
bool ReadFrameRegion(const FJsonObject& Params, FVector4d& Region)
{
	if (!Params.HasField(TEXT("region")))
	{
		return true;
	}
	const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
	if (!Params.TryGetArrayField(TEXT("region"), Values) || Values->Num() != 4)
	{
		return false;
	}
	for (int32 Index = 0; Index < 4; ++Index)
	{
		const auto& Value = (*Values)[Index];
		if (Value->Type != EJson::Number || !Value->TryGetNumber(Region[Index]) || !FMath::IsFinite(Region[Index]))
		{
			return false;
		}
	}
	return Region.X >= 0 && Region.Y >= 0 && Region.Z > 0 && Region.W > 0
		&& Region.X < 100 && Region.Y < 100 && Region.X + Region.Z <= 100 && Region.Y + Region.W <= 100;
}

FIntRect FramePixelRect(FIntPoint Size, const FVector4d& Region)
{
	const FIntPoint Min(FMath::Min(FMath::FloorToInt(Size.X * Region.X / 100), Size.X - 1),
		FMath::Min(FMath::FloorToInt(Size.Y * Region.Y / 100), Size.Y - 1));
	return FIntRect(Min.X, Min.Y,
		FMath::Clamp(FMath::CeilToInt(Size.X * (Region.X + Region.Z) / 100), Min.X + 1, Size.X),
		FMath::Clamp(FMath::CeilToInt(Size.Y * (Region.Y + Region.W) / 100), Min.Y + 1, Size.Y));
}

bool ReadCompositedFrame(UGameViewportClient& Client, const FVector4d& Region, TArray<FColor>& Pixels, FIntPoint& Size)
{
	const TSharedPtr<SViewport> Widget = Client.GetGameViewportWidget();
	if (!FApp::CanEverRender() || !FSlateApplication::IsInitialized() || !Widget)
	{
		return false;
	}
	FSlateApplication& Slate = FSlateApplication::Get();
	FWidgetPath Path;
	if (!Slate.GeneratePathToWidgetUnchecked(Widget.ToSharedRef(), Path))
	{
		return false;
	}
	// Use the same screen-space extent that Slate uses for its widget screenshot.
	const FVector2D Extent = Path.Widgets[Path.Widgets.Num() - 1].Geometry.GetDrawSize();
	const FIntPoint ViewportSize(FMath::TruncToInt(Extent.X), FMath::TruncToInt(Extent.Y));
	if (ViewportSize.X <= 0 || ViewportSize.Y <= 0)
	{
		return false;
	}
	FIntVector Dimensions;
	if (!Slate.TakeScreenshot(Widget.ToSharedRef(), FramePixelRect(ViewportSize, Region), Pixels, Dimensions))
	{
		return false;
	}
	Size = FIntPoint(Dimensions.X, Dimensions.Y);
	return true;
}

TSharedRef<FJsonObject> FrameError(const TCHAR* Code, const FString& Detail = {})
{
	return MCPResponse::Fail(MakeShared<FJsonObject>(), Code, Detail);
}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleViewportFrame(const TSharedPtr<FJsonObject>& Params)
{
	double Quality = 50;
	double MaxLongEdge = 1280;
	bool bIncludeUi = true;
	FVector4d Region(0, 0, 100, 100);
	if (Params)
	{
		if (!ReadFrameRegion(*Params, Region))
		{
			return FrameError(TEXT("invalid_frame_region"), TEXT("Use [x, y, width, height] in percent, entirely inside the viewport."));
		}
		if (Params->HasField(TEXT("quality")) && (!Params->TryGetNumberField(TEXT("quality"), Quality)
			|| !FMath::IsFinite(Quality) || Quality < 1 || Quality > 100 || Quality != FMath::TruncToDouble(Quality)))
		{
			return FrameError(TEXT("invalid_frame_quality"), TEXT("Use an integer from 1 to 100."));
		}
		if (Params->HasField(TEXT("maxLongEdge")) && (!Params->TryGetNumberField(TEXT("maxLongEdge"), MaxLongEdge)
			|| !FMath::IsFinite(MaxLongEdge) || MaxLongEdge < 160 || MaxLongEdge > 2048 || MaxLongEdge != FMath::TruncToDouble(MaxLongEdge)))
		{
			return FrameError(TEXT("invalid_frame_size"), TEXT("Use a longest edge from 160 to 2048 pixels."));
		}
		Params->TryGetBoolField(TEXT("ui"), bIncludeUi);
	}

	UGameInstance* GameInstance = GEditor && GEditor->PlayWorld ? GEditor->PlayWorld->GetGameInstance() : nullptr;
	UGameViewportClient* Client = GameInstance ? GameInstance->GetGameViewportClient() : nullptr;
	FIntPoint Size;
	TArray<FColor> Pixels;
	if (bIncludeUi && Client)
	{
		if (!ReadCompositedFrame(*Client, Region, Pixels, Size))
		{
			return FrameError(TEXT("pie_ui_capture_unavailable"));
		}
	}
	else
	{
		FViewport* Viewport = Client ? Client->GetGameViewport() : (GEditor ? GEditor->GetActiveViewport() : nullptr);
		if (!Viewport)
		{
			return FrameError(TEXT("no_active_viewport"));
		}
		const FIntPoint ViewportSize = Viewport->GetSizeXY();
		if (ViewportSize.X <= 0 || ViewportSize.Y <= 0)
		{
			return FrameError(TEXT("viewport_not_ready"));
		}
		const FIntRect Rect = FramePixelRect(ViewportSize, Region);
		if (!Viewport->ReadPixels(Pixels, FReadSurfaceDataFlags(RCM_UNorm, CubeFace_MAX), Rect))
		{
			return FrameError(TEXT("read_pixels_failed"));
		}
		Size = Rect.Size();
	}
	if (Pixels.Num() != static_cast<int64>(Size.X) * Size.Y)
	{
		return FrameError(TEXT("read_pixels_failed"));
	}

	const int32 LongEdge = FMath::Max(Size.X, Size.Y);
	FIntPoint EncodedSize = Size;
	TArray<FColor> Resized;
	if (LongEdge > MaxLongEdge)
	{
		const double Scale = MaxLongEdge / LongEdge;
		EncodedSize = FIntPoint(FMath::Max(1, FMath::RoundToInt(Size.X * Scale)), FMath::Max(1, FMath::RoundToInt(Size.Y * Scale)));
		FImageUtils::ImageResize(Size.X, Size.Y, Pixels, EncodedSize.X, EncodedSize.Y, Resized, false);
	}
	const TArray<FColor>& Image = Resized.IsEmpty() ? Pixels : Resized;
	TArray64<uint8> Jpeg;
	if (!FImageUtils::CompressImage(Jpeg, TEXT("jpg"), FImageView(Image.GetData(), EncodedSize.X, EncodedSize.Y), static_cast<int32>(Quality)))
	{
		return FrameError(TEXT("frame_encode_failed"));
	}

	const FString Directory = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("MCPScreenshots"));
	IFileManager::Get().MakeDirectory(*Directory, true);
	const FString Path = FPaths::ConvertRelativePathToFull(FPaths::Combine(Directory, FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".jpg")));
	if (!FFileHelper::SaveArrayToFile(Jpeg, *Path))
	{
		return FrameError(TEXT("frame_write_failed"), Path);
	}
	const auto Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("path"), Path);
	Result->SetNumberField(TEXT("width"), EncodedSize.X);
	Result->SetNumberField(TEXT("height"), EncodedSize.Y);
	Result->SetNumberField(TEXT("quality"), Quality);
	return MCPResponse::Ok(Result);
}
