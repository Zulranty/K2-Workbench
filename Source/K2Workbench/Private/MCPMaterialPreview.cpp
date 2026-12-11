#include "MCPCommandHandler.h"

#include "MCPResponse.h"

#include "CanvasTypes.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Editor.h"
#include "Engine/TextureRenderTarget2D.h"
#include "EngineModule.h"
#include "Framework/Application/SlateApplication.h"
#include "ImageUtils.h"
#include "IMaterialEditor.h"
#include "Interfaces/ISlateRHIRendererModule.h"
#include "LegacyScreenPercentageDriver.h"
#include "HAL/FileManager.h"
#include "Materials/Material.h"
#include "MaterialShared.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Modules/ModuleManager.h"
#include "RendererInterface.h"
#include "RenderingThread.h"
#include "Rendering/DrawElements.h"
#include "Rendering/SlateDrawBuffer.h"
#include "RHI.h"
#include "SceneView.h"
#include "SlateMaterialBrush.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "ThumbnailHelpers.h"
#include "ThumbnailRendering/ThumbnailManager.h"
#include "Widgets/SVirtualWindow.h"

namespace
{
	class FMaterialCaptureScene final : public FThumbnailPreviewScene
	{
		UStaticMeshComponent* Mesh;
		bool bPlane;

	public:
		FMaterialCaptureScene(UMaterialInterface& Material, bool bInPlane)
			: FThumbnailPreviewScene(FConstructionValues().SetCreateSkySphere(false)
				.SetSkyCubeMap(false).SetCreateFloorPlane(false))
			, Mesh(NewObject<UStaticMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient))
			, bPlane(bInPlane)
		{
			auto& Thumbnails = UThumbnailManager::Get();
			Mesh->SetStaticMesh(bPlane ? Thumbnails.EditorPlane.Get() : Thumbnails.EditorSphere.Get());
			Mesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			Mesh->SetMaterial(0, &Material);
			FTransform Transform(bPlane ? FRotator(0, -90, 0) : FRotator::ZeroRotator);
			const auto Bounds = Mesh->CalcBounds(Transform);
			Transform.SetLocation(-Bounds.Origin);
			AddComponent(Mesh, Transform);
		}

	protected:
		void GetViewMatrixParameters(const float Fov, FVector& Origin, float& Pitch, float& Yaw, float& Zoom) const override
		{
			const auto& Bounds = Mesh->Bounds;
			Origin = FVector::ZeroVector;
			Pitch = bPlane ? 0.0f : -20.0f;
			Yaw = -135.0f;
			Zoom = Bounds.SphereRadius * 1.15f / FMath::Tan(FMath::DegreesToRadians(Fov * 0.5f));
		}
	};

	bool DrawUiMaterial(UMaterialInterface& Material, FRenderTarget& Target, const FVector2D& Size, double Seconds)
	{
		if (!FSlateApplication::IsInitialized()) return false;
		auto* Slate = FSlateApplication::Get().GetRenderer();
		if (!Slate) return false;
		const FSlateMaterialBrush Brush(Material, Size);
		const auto Window = SNew(SVirtualWindow).Size(Size);
		const auto Geometry = FGeometry::MakeRoot(Size, FSlateLayoutTransform());
		const auto Renderer = FModuleManager::LoadModuleChecked<ISlateRHIRendererModule>(TEXT("SlateRHIRenderer"))
			.CreateSlate3DRenderer(true);
		{
			FScopeLock Resources(Slate->GetResourceCriticalSection());
			ISlate3DRenderer::FScopedAcquireDrawBuffer Lease(*Renderer);
			auto& Buffer = Lease.GetDrawBuffer();
			Buffer.ViewOffset = FVector2D::ZeroVector;
			auto& Elements = Buffer.AddWindowElementList(Window);
			FSlateDrawElement::MakeBox(Elements, 0, Geometry.ToPaintGeometry(), &Brush);
			Renderer->DrawWindow_GameThread(Buffer);
			const FRenderThreadUpdateContext Pass{ &Buffer, Seconds, 0, Seconds, 0, &Target, &Renderer.Get(), true };
			Slate->AddWidgetRendererUpdate(Pass, false);
		}
		FlushRenderingCommands();
		return true;
	}

	bool RenderMaterial(UMaterialInterface& Material, const FIntPoint& Size, bool bPlane, double Seconds, TArray<FColor>& Pixels)
	{
		auto* Target = NewObject<UTextureRenderTarget2D>(GetTransientPackage());
		Target->ClearColor = FLinearColor::Transparent;
		Target->InitCustomFormat(Size.X, Size.Y, PF_B8G8R8A8, false);
		Target->UpdateResourceImmediate(true);
		auto* Resource = Target->GameThread_GetRenderTargetResource();
		const bool bUiMaterial = Material.GetMaterial()->IsUIMaterial();
		if (bUiMaterial)
		{
			if (!DrawUiMaterial(Material, *Resource, FVector2D(Size.X, Size.Y), Seconds)) return false;
		}
		else
		{
			const FGameTime Time = FGameTime::CreateUndilated(Seconds, 0);
			FCanvas Canvas(Resource, nullptr, Time, GMaxRHIFeatureLevel);
			Canvas.SetRenderTargetRect(FIntRect(0, 0, Size.X, Size.Y));
			Canvas.Clear(FLinearColor::Black);
			FMaterialCaptureScene Scene(Material, bPlane || Material.GetMaterial()->ShouldForcePlanePreview());
			FSceneViewFamilyContext Views(FSceneViewFamily::ConstructionValues(
				Resource, Scene.GetScene(), FEngineShowFlags(ESFIM_Game)).SetTime(Time));
			Views.EngineShowFlags.DisableAdvancedFeatures();
			Views.EngineShowFlags.SetSeparateTranslucency(false);
			Views.EngineShowFlags.SetMotionBlur(false);
			Views.EngineShowFlags.SetAntiAliasing(false);
			Views.EngineShowFlags.SetEyeAdaptation(false);
			Views.EngineShowFlags.SetReflectionEnvironment(false);
			Views.SetScreenPercentageInterface(new FLegacyScreenPercentageDriver(Views, 1.0f));
			if (!Scene.CreateView(&Views, 0, 0, Size.X, Size.Y)) return false;
			GetRendererModule().BeginRenderingViewFamily(&Canvas, &Views);
			Canvas.Flush_GameThread();
			FlushRenderingCommands();
		}

		if (!Resource->ReadPixels(Pixels) || Pixels.Num() != Size.X * Size.Y) return false;
		if (!bUiMaterial)
		{
			for (FColor& Pixel : Pixels) Pixel.A = 255;
		}
		return true;
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleMaterialPreview(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Shape = TEXT("sphere");
	double Seconds = 0, Width = 512, Height = 512;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path))
	{
		return MCPResponse::Error(TEXT("missing_path: provide a Material or Material Instance path"));
	}
	Params->TryGetStringField(TEXT("shape"), Shape);
	Params->TryGetNumberField(TEXT("time"), Seconds);
	Params->TryGetNumberField(TEXT("width"), Width);
	Params->TryGetNumberField(TEXT("height"), Height);
	if ((!Shape.Equals(TEXT("plane")) && !Shape.Equals(TEXT("sphere"))) || !FMath::IsFinite(Seconds)
		|| Seconds < 0 || !FMath::IsFinite(Width) || !FMath::IsFinite(Height)
		|| Width < 32 || Height < 32 || Width > 2048 || Height > 2048
		|| Width != FMath::FloorToDouble(Width) || Height != FMath::FloorToDouble(Height))
	{
		return MCPResponse::Error(TEXT("invalid_material_preview: use sphere or plane, 32 to 2048 pixels and nonnegative time"));
	}
	if (!FApp::CanEverRender() || GUsingNullRHI)
	{
		return MCPResponse::Error(TEXT("material_render_unavailable: start Unreal Editor with rendering enabled"));
	}
	if (!Path.Contains(TEXT(".")))
	{
		Path += TEXT(".") + FPackageName::GetShortName(Path);
	}
	auto* Asset = LoadObject<UMaterialInterface>(nullptr, *Path);
	if (!Asset)
	{
		return MCPResponse::Error(TEXT("material_not_found: ") + Path);
	}
	auto* Material = Asset;
	auto* Subsystem = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr;
	auto* Editor = Subsystem ? Subsystem->FindEditorForAsset(Asset, false) : nullptr;
	if (Editor && Editor->GetEditorName() == TEXT("MaterialEditor"))
	{
		if (auto* Active = static_cast<IMaterialEditor*>(Editor)->GetMaterialInterface())
		{
			Material = Active;
		}
	}
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8
	auto* Shader = Material->GetMaterialResource(GMaxRHIShaderPlatform);
#else
	auto* Shader = Material->GetMaterialResource(GMaxRHIFeatureLevel);
#endif
	if (!Material->GetMaterial() || !Shader)
	{
		return MCPResponse::Error(TEXT("material_preview_unavailable: no shader resource for the editor platform"));
	}
	// Finish the cache lookup before requesting missing jobs. A patch can render again
	// in the same editor tick, before the usual shader manager tick submits those jobs.
	Shader->FinishCacheShaders();
	Material->EnsureIsComplete();
	Shader->FinishCompilation();
	if (!Shader->IsGameThreadShaderMapComplete() || !Shader->GetCompileErrors().IsEmpty())
	{
		return MCPResponse::Error(TEXT("material_preview_unavailable: shader map incomplete or compilation failed"));
	}
	FlushRenderingCommands();
	const FIntPoint Size(static_cast<int32>(Width), static_cast<int32>(Height));
	TArray<FColor> Pixels;
	if (!RenderMaterial(*Material, Size, Shape == TEXT("plane"), Seconds, Pixels))
	{
		return MCPResponse::Error(TEXT("material_preview_failed: could not read the render target"));
	}
	TArray64<uint8> Png;
	FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, Png);
	const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("K2Workbench/MaterialPreviews")));
	const FString File = FPaths::Combine(Directory, FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".png"));
	if (Png.IsEmpty() || !IFileManager::Get().MakeDirectory(*Directory, true) || !FFileHelper::SaveArrayToFile(Png, *File))
	{
		return MCPResponse::Error(TEXT("material_preview_failed: could not save the PNG"));
	}
	const auto Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("path"), File);
	Result->SetNumberField(TEXT("width"), Size.X);
	Result->SetNumberField(TEXT("height"), Size.Y);
	Result->SetNumberField(TEXT("time"), Seconds);
	Result->SetStringField(TEXT("shape"), Material->GetMaterial()->IsUIMaterial() ? TEXT("ui") : Shape);
	return MCPResponse::Ok(Result);
}
