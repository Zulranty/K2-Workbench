#pragma once

#include "Animation/WidgetAnimation.h"
#include "Components/Widget.h"
#include "WidgetBlueprint.h"

namespace MCPWidgetGuids
{
	// Match the compiler's source enumeration, including named slot contents and animations.
	inline bool Prepare(UBlueprint& Blueprint, FString& Error, bool bRepair = true)
	{
		auto* WidgetBlueprint = Cast<UWidgetBlueprint>(&Blueprint);
		if (!WidgetBlueprint || !WidgetBlueprint->WidgetTree) return true;

		TMap<FName, const UObject*> Sources;
		const auto AddSource = [&Sources, &Error](const UObject* Source)
		{
			const FName Name = Source->GetFName();
			if (const auto* Previous = Sources.FindRef(Name); Previous && Previous != Source)
			{
				Error = TEXT("widget_guid_conflict: multiple Designer objects named ") + Name.ToString();
				return;
			}
			Sources.Add(Name, Source);
		};
		WidgetBlueprint->ForEachSourceWidget([&AddSource](UWidget* Widget) { AddSource(Widget); });
		for (const UWidgetAnimation* Animation : WidgetBlueprint->Animations)
		{
			if (Animation) AddSource(Animation);
		}
		if (!Error.IsEmpty()) return false;

		auto& Current = WidgetBlueprint->WidgetVariableNameToGuidMap;
		TMap<FName, FGuid> Repaired;
		TMap<FGuid, FName> Owners;
		for (const auto& Entry : Sources)
		{
			const FGuid Guid = Current.FindRef(Entry.Key);
			if (!Guid.IsValid()) continue;
			if (const auto* Other = Owners.Find(Guid))
			{
				Error = TEXT("widget_guid_conflict: ") + Other->ToString() + TEXT(" and ") + Entry.Key.ToString()
					+ TEXT(" share a valid GUID. Resolve the ambiguous references in the Designer.");
				return false;
			}
			Owners.Add(Guid, Entry.Key);
			Repaired.Add(Entry.Key, Guid);
		}
		if (Repaired.Num() == Sources.Num() && Repaired.Num() == Current.Num()) return true;
		if (!bRepair)
		{
			Error = TEXT("widget_guid_repair_required: compile with K2 Workbench to repair this Designer's GUID table first");
			return false;
		}
		for (const auto& Entry : Sources)
		{
			if (Repaired.Contains(Entry.Key)) continue;
			FGuid Guid = FGuid::NewDeterministicGuid(Entry.Value->GetPathName());
			while (Owners.Contains(Guid) || !Guid.IsValid()) Guid = FGuid::NewGuid();
			Owners.Add(Guid, Entry.Key);
			Repaired.Add(Entry.Key, Guid);
		}
		WidgetBlueprint->Modify();
		Current = MoveTemp(Repaired);
		WidgetBlueprint->MarkPackageDirty();
		return true;
	}
}
