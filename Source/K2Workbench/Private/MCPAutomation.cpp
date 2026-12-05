#include "MCPCommandHandler.h"
#include "MCPResponse.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "IAutomationControllerModule.h"
#include "Misc/AutomationTest.h"

namespace
{
IAutomationControllerManagerRef AutomationController()
{
	return FModuleManager::LoadModuleChecked<IAutomationControllerModule>(TEXT("AutomationController")).GetAutomationController();
}

TSharedRef<FJsonObject> AutomationStatus(IAutomationControllerManager& Controller)
{
	const auto State = Controller.GetTestState();
	const bool bControllerRunning = State == EAutomationControllerModuleState::Running;
	int32 PIEWorldCount = 0;
	for (const FWorldContext& Context : GEngine->GetWorldContexts())
	{
		if (Context.WorldType == EWorldType::PIE)
		{
			++PIEWorldCount;
		}
	}
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("controllerState"), bControllerRunning ? TEXT("Running") :
		State == EAutomationControllerModuleState::Ready ? TEXT("Ready") : TEXT("Disabled"));
	Result->SetBoolField(TEXT("controllerRunning"), bControllerRunning);
	Result->SetBoolField(TEXT("workerRunning"), GIsAutomationTesting);
	Result->SetNumberField(TEXT("pieWorldCount"), PIEWorldCount);
	Result->SetBoolField(TEXT("keepPIEOpen"), Controller.KeepPIEOpen());
	Result->SetBoolField(TEXT("stopped"), !bControllerRunning && !GIsAutomationTesting && PIEWorldCount == 0);
	return Result;
}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleAutomationStatus(const TSharedPtr<FJsonObject>& Params)
{
	return MCPResponse::Ok(AutomationStatus(*AutomationController()));
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleStopAutomationTests(const TSharedPtr<FJsonObject>& Params)
{
	const auto Controller = AutomationController();
	// Avoid clearing completed reports on an idle/idempotent stop.
	if (Controller->GetTestState() == EAutomationControllerModuleState::Running || GIsAutomationTesting)
	{
		Controller->StopTests();
	}
	// StopTests sends asynchronous worker cancellation. End PIE even when KeepPIEOpen is set;
	// the client must poll status until the worker and the PIE worlds have actually stopped.
	if (GEditor->IsPlaySessionRequestQueued()) GEditor->CancelRequestPlaySession();
	if (GEditor->PlayWorld) GEditor->RequestEndPlayMap();
	const auto Result = AutomationStatus(*Controller);
	Result->SetBoolField(TEXT("stopRequested"), true);
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleSetAutomationKeepPIEOpen(const TSharedPtr<FJsonObject>& Params)
{
	bool bEnabled = false;
	if (!Params || !Params->TryGetBoolField(TEXT("enabled"), bEnabled))
	{
		return MCPResponse::Fail(MakeShared<FJsonObject>(), TEXT("invalid_params"), TEXT("enabled must be a boolean"));
	}
	const auto Controller = AutomationController();
	const bool bPrevious = Controller->KeepPIEOpen();
	Controller->SetKeepPIEOpen(bEnabled);
	const auto Result = AutomationStatus(*Controller);
	Result->SetBoolField(TEXT("previousKeepPIEOpen"), bPrevious);
	return MCPResponse::Ok(Result);
}
