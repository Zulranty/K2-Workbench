#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleManager.h"
#include "Templates/UniquePtr.h"

class FRustUAssetLiveEditor;

class FMCPTcpServer;

/**
 * Editor module for the Unreal MCP Bridge plugin.
 * Owns the lifetime of the local TCP listener used to serve MCP bridge requests.
 */
class FK2WorkbenchModule : public IModuleInterface
{
public:
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

private:
	TUniquePtr<FRustUAssetLiveEditor> AssetEditor;
	FDelegateHandle BeforeExit;
	TSharedPtr<FMCPTcpServer> TcpServer;
};

