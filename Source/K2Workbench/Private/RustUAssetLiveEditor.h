#pragma once

#include "CoreMinimal.h"

class FRustUAssetLiveEditor
{
public:
	FRustUAssetLiveEditor();
	~FRustUAssetLiveEditor();

	void Start();
	void Stop();

private:
	struct FState;
	TUniquePtr<FState> State;
};
