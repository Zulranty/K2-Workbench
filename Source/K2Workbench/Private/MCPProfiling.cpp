#include "MCPProfiling.h"

#include "Dom/JsonValue.h"
#include "DynamicRHI.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "MCPCommandHandler.h"
#include "MCPResponse.h"
#include "Misc/App.h"
#include "Misc/CoreDelegates.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "ProfilingDebugging/MiscTrace.h"
#include "ProfilingDebugging/TraceAuxiliary.h"
#include "RenderingThread.h"
#include "RHI.h"
#include "Serialization/JsonSerializer.h"
#include "Trace/Trace.h"
#include "UnrealClient.h"

namespace
{
constexpr int32 MaxFrames = 32768;

struct FProfileFrame
{
	double ElapsedMs;
	double FrameMs;
	uint32 GameCycles;
	uint32 RenderCycles;
	uint32 GpuCycles;
};

struct FProfileRun
{
	FString Id;
	FString Directory;
	FString TracePath;
	FString Channels;
	TMap<FString, bool> PreviousChannels;
	TWeakObjectPtr<UWorld> World;
	TSharedPtr<FJsonObject> Context;
	TArray<FProfileFrame> Frames;
	FDelegateHandle EndFrame;
	FDelegateHandle EndPIE;
	double Start = 0.0;
	double PreviousFrame = 0.0;
	double DurationMs = 0.0;
	double BudgetMs = 0.0;
	bool bCapture = false;
	bool bRendered = false;
};

TUniquePtr<FProfileRun> ActiveRun;
FString LastId;
FString LastError;

FString ProfileDirectory(const FString& Id)
{
	return FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("Saved/K2Workbench/Profiles") / Id);
}

bool ReadProfileId(const TSharedPtr<FJsonObject>& Params, FString& Id)
{
	FGuid Guid;
	if (!Params || !Params->TryGetStringField(TEXT("id"), Id) || !FGuid::ParseExact(Id, EGuidFormats::Digits, Guid))
	{
		return false;
	}
	Id.ToLowerInline();
	return true;
}

TSharedRef<FJsonObject> ProfileState(const FString& Id, const TCHAR* State, const FString& Error = {})
{
	const auto Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("id"), Id);
	Result->SetStringField(TEXT("state"), State);
	if (!Error.IsEmpty())
	{
		Result->SetStringField(TEXT("error"), Error);
	}
	return MCPResponse::Ok(Result);
}

TSharedPtr<FJsonObject> ReadProfileContext(const UWorld& World, double DurationMs, const FString& Scenario)
{
	const auto Context = MakeShared<FJsonObject>();
	FString Map = World.GetPackage()->GetName();
	Context->SetStringField(TEXT("map"), UWorld::RemovePIEPrefix(Map));
	Context->SetStringField(TEXT("engine"), FEngineVersion::Current().ToString(EVersionComponent::Patch));
	Context->SetStringField(TEXT("rhi"), GDynamicRHI ? GDynamicRHI->GetName() : TEXT("Unavailable"));
	Context->SetNumberField(TEXT("durationMs"), DurationMs);
	int32 PIEWorlds = 0;
	for (const FWorldContext& WorldContext : GEngine->GetWorldContexts())
	{
		PIEWorlds += WorldContext.WorldType == EWorldType::PIE && WorldContext.World() ? 1 : 0;
	}
	Context->SetNumberField(TEXT("pieWorlds"), PIEWorlds);
	if (!Scenario.IsEmpty())
	{
		Context->SetStringField(TEXT("scenario"), Scenario);
	}
	if (const UGameViewportClient* ViewportClient = World.GetGameViewport(); ViewportClient && ViewportClient->Viewport)
	{
		const FIntPoint Size = ViewportClient->Viewport->GetSizeXY();
		Context->SetStringField(TEXT("viewport"), FString::Printf(TEXT("%dx%d"), Size.X, Size.Y));
	}
	for (const TCHAR* Setting : {TEXT("r.VSync"), TEXT("t.MaxFPS"), TEXT("r.ScreenPercentage"), TEXT("r.DynamicRes.OperationMode")})
	{
		if (const IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Setting))
		{
			Context->SetStringField(Setting, Variable->GetString());
		}
	}
	return Context;
}

void WriteProfileCycles(TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>& Writer, uint32 Cycles)
{
	if (Cycles > 0)
	{
		Writer.WriteValue(FPlatformTime::ToMilliseconds(Cycles));
	}
	else
	{
		Writer.WriteNull();
	}
}

bool WriteProfile(const FProfileRun& Run, double ElapsedMs)
{
	FString Record;
	const auto Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Record);
	Writer->WriteObjectStart();
	Writer->WriteValue(TEXT("kind"), Run.bCapture ? TEXT("capture") : TEXT("sample"));
	Writer->WriteValue(TEXT("elapsedMs"), ElapsedMs);
	Writer->WriteValue(TEXT("engineDir"), FPaths::ConvertRelativePathToFull(FPaths::EngineDir()));
	FJsonSerializer::Serialize(MakeShared<FJsonValueObject>(Run.Context), TEXT("context"), Writer, false);
	if (Run.bCapture)
	{
		Writer->WriteValue(TEXT("channels"), Run.Channels);
	}
	else
	{
		Writer->WriteValue(TEXT("budgetMs"), Run.BudgetMs);
		Writer->WriteArrayStart(TEXT("frames"));
		for (const FProfileFrame& Frame : Run.Frames)
		{
			Writer->WriteArrayStart();
			Writer->WriteValue(Frame.ElapsedMs);
			Writer->WriteValue(Frame.FrameMs);
			WriteProfileCycles(*Writer, Frame.GameCycles);
			WriteProfileCycles(*Writer, Frame.RenderCycles);
			WriteProfileCycles(*Writer, Frame.GpuCycles);
			Writer->WriteArrayEnd();
		}
		Writer->WriteArrayEnd();
	}
	Writer->WriteObjectEnd();
	Writer->Close();

	const FString File = Run.Directory / TEXT("run.json");
	const FString Temp = Run.Directory / TEXT("run.tmp");
	return FFileHelper::SaveStringToFile(Record, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) &&
		IFileManager::Get().Move(*File, *Temp, false);
}

TMap<FString, bool> ReadProfileChannels()
{
	TMap<FString, bool> Channels;
#if UE_TRACE_ENABLED
	UE::Trace::EnumerateChannels([](const UE::Trace::FChannelInfo& Info, void* User)
	{
		if (!Info.bIsReadOnly)
		{
			static_cast<TMap<FString, bool>*>(User)->Add(ANSI_TO_TCHAR(Info.Name), Info.bIsEnabled);
		}
		return true;
	}, &Channels);
#endif
	return Channels;
}

void RestoreProfileChannels(const FProfileRun& Run)
{
#if UE_TRACE_ENABLED
	const TMap<FString, bool> Current = ReadProfileChannels();
	for (const TPair<FString, bool>& Channel : Run.PreviousChannels)
	{
		if (const bool* Enabled = Current.Find(Channel.Key); Enabled && *Enabled != Channel.Value)
		{
			UE::Trace::ToggleChannel(*Channel.Key, Channel.Value);
		}
	}
#endif
}

void FinishProfile(FString Error = {})
{
	if (!ActiveRun)
	{
		return;
	}
	const TUniquePtr<FProfileRun> Run = MoveTemp(ActiveRun);
	FCoreDelegates::OnEndFrame.Remove(Run->EndFrame);
	FEditorDelegates::PrePIEEnded.Remove(Run->EndPIE);
	const double ElapsedMs = (FPlatformTime::Seconds() - Run->Start) * 1000.0;
	if (Run->bCapture)
	{
		if (FPaths::IsSamePath(FTraceAuxiliary::GetTraceDestinationString(), Run->TracePath))
		{
			TRACE_BOOKMARK(TEXT("K2 Profile End"));
			if (!FTraceAuxiliary::Stop() && Error.IsEmpty())
			{
				Error = TEXT("Unreal could not finish the trace.");
			}
			RestoreProfileChannels(*Run);
		}
		else
		{
			if (!FTraceAuxiliary::IsConnected())
			{
				RestoreProfileChannels(*Run);
			}
			if (Error.IsEmpty())
			{
				Error = TEXT("The profile trace stopped or was replaced during the capture.");
			}
		}
	}
	else if (Run->Frames.IsEmpty() && Error.IsEmpty())
	{
		Error = TEXT("No full editor frames completed in the sampling window.");
	}
	if (Error.IsEmpty() && !WriteProfile(*Run, ElapsedMs))
	{
		Error = TEXT("Could not write the profile artifact.");
	}
	LastId = Run->Id;
	LastError = MoveTemp(Error);
}

void ObserveFrame()
{
	FProfileRun& Run = *ActiveRun;
	if (!GEditor || !Run.World.IsValid() || GEditor->PlayWorld != Run.World.Get())
	{
		FinishProfile(TEXT("The PIE world changed during profiling."));
		return;
	}
	const double Now = FPlatformTime::Seconds();
	const double ElapsedMs = (Now - Run.Start) * 1000.0;
	if (!Run.bCapture)
	{
		if (Run.PreviousFrame > 0.0)
		{
			if (Run.Frames.Num() >= MaxFrames)
			{
				FinishProfile(TEXT("Frame limit reached. Use a shorter sample."));
				return;
			}
			Run.Frames.Add({ElapsedMs, (Now - Run.PreviousFrame) * 1000.0, GGameThreadTime,
				Run.bRendered ? GRenderThreadTime : 0, Run.bRendered ? RHIGetGPUFrameCycles() : 0});
		}
		Run.PreviousFrame = Now;
	}
	if (ElapsedMs >= Run.DurationMs)
	{
		FinishProfile();
	}
}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleProfileBegin(const TSharedPtr<FJsonObject>& Params)
{
	FString Id;
	FString Action;
	double DurationMs = 0.0;
	double BudgetMs = 16.67;
	if (!ReadProfileId(Params, Id) || !Params->TryGetStringField(TEXT("action"), Action) ||
		(Action != TEXT("sample") && Action != TEXT("capture")) ||
		!Params->TryGetNumberField(TEXT("durationMs"), DurationMs) ||
		!FMath::IsFinite(DurationMs) || DurationMs < 250.0 || DurationMs > 30000.0)
	{
		return MCPResponse::Error(TEXT("Provide a profile ID, sample or capture, and durationMs from 250 to 30000."));
	}
	if (Params->HasField(TEXT("budgetMs")) && (!Params->TryGetNumberField(TEXT("budgetMs"), BudgetMs) ||
		!FMath::IsFinite(BudgetMs) || BudgetMs < 1.0 || BudgetMs > 1000.0))
	{
		return MCPResponse::Error(TEXT("budgetMs must be between 1 and 1000."));
	}
	if (ActiveRun)
	{
		return MCPResponse::Error(TEXT("An editor profile is already running."));
	}
	UWorld* World = GEditor ? GEditor->PlayWorld.Get() : nullptr;
	if (!World || !World->IsGameWorld())
	{
		return MCPResponse::Error(TEXT("Start Play In Editor before profiling."));
	}
	const bool bCapture = Action == TEXT("capture");
	if (bCapture && FTraceAuxiliary::IsConnected())
	{
		return MCPResponse::Error(TEXT("Unreal already has an active trace. Stop it before starting a Workbench capture."));
	}
	FString Scenario;
	Params->TryGetStringField(TEXT("scenario"), Scenario);
	TUniquePtr<FProfileRun> Run = MakeUnique<FProfileRun>();
	Run->Id = Id;
	Run->Directory = ProfileDirectory(Id);
	Run->Context = ReadProfileContext(*World, DurationMs, Scenario.Left(128));
	Run->World = World;
	Run->DurationMs = DurationMs;
	Run->BudgetMs = BudgetMs;
	Run->bCapture = bCapture;
	Run->bRendered = FApp::CanEverRender() && GDynamicRHI && GDynamicRHI->GetInterfaceType() != ERHIInterfaceType::Null;

	IFileManager& Files = IFileManager::Get();
	if (Files.DirectoryExists(*Run->Directory) || !Files.MakeDirectory(*Run->Directory, true))
	{
		return MCPResponse::Error(TEXT("Could not create a new profile directory."));
	}
	if (bCapture)
	{
		Run->TracePath = Run->Directory / TEXT("capture.utrace");
		Run->Channels = TEXT("cpu,gpu,frame,bookmark");
		Params->TryGetStringField(TEXT("channels"), Run->Channels);
		TArray<FString> Requested;
		Run->Channels.ParseIntoArray(Requested, TEXT(","), false);
		for (const FString& Channel : Requested)
		{
			if (Channel != TEXT("cpu") && Channel != TEXT("gpu") && Channel != TEXT("frame") &&
				Channel != TEXT("bookmark") && Channel != TEXT("task") && Channel != TEXT("loadtime") &&
				Channel != TEXT("file") && Channel != TEXT("counters") && Channel != TEXT("log"))
			{
				return MCPResponse::Error(TEXT("Unknown profile trace channel."));
			}
		}
		Requested.AddUnique(TEXT("bookmark"));
		Run->Channels = FString::Join(Requested, TEXT(","));
		Run->PreviousChannels = ReadProfileChannels();
		FTraceAuxiliary::FOptions Options;
		Options.bExcludeTail = true;
		if (!FTraceAuxiliary::Start(FTraceAuxiliary::EConnectionType::File, *Run->TracePath, *Run->Channels, &Options))
		{
			if (!FTraceAuxiliary::IsConnected())
			{
				RestoreProfileChannels(*Run);
			}
			return MCPResponse::Error(TEXT("Unreal could not start a local Insights capture."));
		}
		TRACE_BOOKMARK(TEXT("K2 Profile Begin"));
	}

	// The frame delegate exists only during a profiling window.
	ActiveRun = MoveTemp(Run);
	ActiveRun->Start = FPlatformTime::Seconds();
	ActiveRun->EndFrame = FCoreDelegates::OnEndFrame.AddStatic(&ObserveFrame);
	ActiveRun->EndPIE = FEditorDelegates::PrePIEEnded.AddLambda([](bool)
	{
		FinishProfile(TEXT("PIE ended before the profile finished."));
	});
	return ProfileState(Id, TEXT("running"));
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleProfileStatus(const TSharedPtr<FJsonObject>& Params)
{
	FString Id;
	if (!ReadProfileId(Params, Id))
	{
		return MCPResponse::Error(TEXT("Provide a profile ID."));
	}
	if (ActiveRun && ActiveRun->Id == Id)
	{
		return ProfileState(Id, TEXT("running"));
	}
	if (Id == LastId && !LastError.IsEmpty())
	{
		return ProfileState(Id, TEXT("failed"), LastError);
	}
	if (FPaths::FileExists(ProfileDirectory(Id) / TEXT("run.json")))
	{
		return ProfileState(Id, TEXT("complete"));
	}
	return MCPResponse::Error(TEXT("Profile ID was not found."));
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleProfileCancel(const TSharedPtr<FJsonObject>& Params)
{
	FString Id;
	if (!ReadProfileId(Params, Id))
	{
		return MCPResponse::Error(TEXT("Provide a profile ID."));
	}
	if (ActiveRun && ActiveRun->Id == Id)
	{
		FinishProfile(TEXT("Profiling was cancelled."));
	}
	return HandleProfileStatus(Params);
}

void MCPProfiling::Shutdown()
{
	FinishProfile(TEXT("The editor closed during profiling."));
}
