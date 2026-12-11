#pragma once

#include "Editor.h"
#include "Editor/Transactor.h"
#include "Engine/Blueprint.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "ScopedTransaction.h"

// Used by editor operations whose structural preview runs Unreal's real mutation APIs.
// Undo only our own record and restore the packages' incoming dirty flags.
class FMCPBlueprintEdit
{
public:
	bool Begin(const FText& Label)
	{
		if (!GEditor || GEditor->PlayWorld || GEditor->IsTransactionActive() || GIsTransacting
			|| !GEditor->CanTransact() || !GEditor->Trans)
		{
			return false;
		}
		Transaction = MakeUnique<FScopedTransaction>(Label);
		Id = GEditor->Trans->GetUndoContext(false).TransactionId;
		return Id.IsValid();
	}

	void Modify(UBlueprint& Blueprint)
	{
		UPackage* Package = Blueprint.GetOutermost();
		if (!OriginalDirtyFlags.Contains(Package))
		{
			OriginalDirtyFlags.Add(Package, Package->IsDirty());
			Blueprint.Modify();
		}
	}

	void Commit() { Transaction.Reset(); }

	bool RollBack(const TArray<UBlueprint*>& Recompile = {})
	{
		Commit();
		UTransactor* Undo = GEditor->Trans;
		const int32 Index = Undo->FindTransactionIndex(Id);
		if (Index != INDEX_NONE && (Undo->GetUndoContext().TransactionId != Id || !GEditor->UndoTransaction(false)))
		{
			return false;
		}
		bool bRestored = true;
		for (auto* Blueprint : Recompile)
		{
			FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
			FKismetEditorUtilities::CompileBlueprint(Blueprint,
				EBlueprintCompileOptions::SkipSave | EBlueprintCompileOptions::SkipGarbageCollection);
			bRestored &= Blueprint->Status != BS_Error;
		}
		for (const auto& Entry : OriginalDirtyFlags)
		{
			Entry.Key->SetDirtyFlag(Entry.Value);
		}
		return bRestored;
	}

private:
	TUniquePtr<FScopedTransaction> Transaction;
	FGuid Id;
	TMap<UPackage*, bool> OriginalDirtyFlags;
};
