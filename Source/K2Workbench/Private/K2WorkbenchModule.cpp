#include "K2WorkbenchModule.h"
#include "MCPTcpServer.h"
#include "MCPProjectIndex.h"
#include "MCPNodeCatalog.h"
#include "MCPPieInput.h"
#include "MCPProfiling.h"
#include "Misc/CoreDelegates.h"
#include "RustUAssetLiveEditor.h"

DEFINE_LOG_CATEGORY_STATIC(LogMCPBridgeModule, Log, All);

static const int32 GMCPBridgePort = 18765;

void FK2WorkbenchModule::StartupModule()
{
	if (IsRunningCommandlet())
	{
		return;
	}

	AssetEditor = MakeUnique<FRustUAssetLiveEditor>();
	AssetEditor->Start();
	BeforeExit = FCoreDelegates::OnEnginePreExit.AddRaw(AssetEditor.Get(), &FRustUAssetLiveEditor::Stop);

	// Registers AssetRegistry delegates immediately (cheap) but defers the potentially
	// expensive full scan/load-every-blueprint work to the first search_project /
	// get_project_overview call (see FMCPProjectIndex::EnsureBuilt).
	FMCPProjectIndex::Initialize();

	// Same deferral rationale: allocating the singleton is free, and the reflection walk
	// that actually fills it waits for the first find_node / get_node_signature call.
	FMCPNodeCatalog::Initialize();

	TcpServer = MakeShared<FMCPTcpServer>();
	if (!TcpServer->Start(GMCPBridgePort))
	{
		UE_LOG(LogMCPBridgeModule, Error, TEXT("K2Workbench failed to start TCP server on port %d"), GMCPBridgePort);
	}
}

void FK2WorkbenchModule::ShutdownModule()
{
	MCPProfiling::Shutdown();
	MCPPieInput::Shutdown();
	if (TcpServer.IsValid())
	{
		TcpServer->Stop();
		TcpServer.Reset();
	}

	FCoreDelegates::OnEnginePreExit.Remove(BeforeExit);
	if (AssetEditor)
	{
		AssetEditor->Stop();
		AssetEditor.Reset();
	}

	FMCPNodeCatalog::Shutdown();
	FMCPProjectIndex::Shutdown();
}

IMPLEMENT_MODULE(FK2WorkbenchModule, K2Workbench)

