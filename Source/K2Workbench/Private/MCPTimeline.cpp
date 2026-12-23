// Reading a Timeline, which nothing here could do.
//
// A Timeline is how a Blueprint animates anything over time without an animation asset: aim-down-
// sights, a door swinging, a fade, a camera lerp, a charge meter filling. It is ordinary, common,
// and was completely invisible to this server. `Blueprint->Timelines` was read by no file at all,
// and the project index did not know the name either, so searching for "TL_Aim" - a timeline that
// plainly exists and shows up as an entry point in explain_graph - returned zero hits.
//
// So a request like "make aiming smoother" or "the door closes too fast" had no route in. The model
// could see the node that plays the timeline and nothing about what the timeline does: not its
// length, not whether it loops, not the shape of the curve driving it, not which function each event
// track fires. That is the whole content of the feature.
//
// What is returned is deliberately the shape of the thing rather than every key: a curve can hold
// hundreds of points and dumping them would cost more than reading the Blueprint. Length, mode,
// flags, and each track with its curve and key count answers "what is this and what would I change";
// the keys themselves are one more call away for the rare case that needs them.

#include "MCPCommandHandler.h"

#include "MCPResponse.h"
#include "MCPBlueprintEdit.h"

#include "Curves/CurveFloat.h"
#include "Curves/CurveLinearColor.h"
#include "Curves/CurveVector.h"
#include "Engine/Blueprint.h"
#include "Engine/TimelineTemplate.h"
#include "K2Node_Timeline.h"
#include "Kismet2/Kismet2NameValidators.h"

namespace
{
	/** ETimelineLengthMode as the words the editor uses, not a number nobody can read. */
	FString LengthModeName(const TEnumAsByte<ETimelineLengthMode>& Mode)
	{
		return Mode == TL_TimelineLength ? TEXT("fixed") : TEXT("lastKeyFrame");
	}

	/**
	 * The bits of a curve worth reporting without printing it.
	 *
	 * `keys` is the count rather than the values: what a caller usually needs is whether a curve is
	 * a straight two-key ramp or a hand-shaped ease, and that is answered by the count plus the
	 * first and last value. An external curve asset is named instead, because that is a different
	 * thing to edit - it is shared, and changing it changes every timeline using it.
	 */
	void DescribeFloatCurve(const TSharedRef<FJsonObject>& Out, const UCurveFloat* Curve, bool bExternal)
	{
		if (!Curve)
		{
			Out->SetStringField(TEXT("curve"), TEXT("none"));
			return;
		}
		if (bExternal)
		{
			Out->SetStringField(TEXT("externalCurveAsset"), Curve->GetPathName());
		}
		const FRichCurve& Rich = Curve->FloatCurve;
		Out->SetNumberField(TEXT("keys"), Rich.GetNumKeys());
		float MinTime = 0.f, MaxTime = 0.f;
		Rich.GetTimeRange(MinTime, MaxTime);
		float MinValue = 0.f, MaxValue = 0.f;
		Rich.GetValueRange(MinValue, MaxValue);
		// Rounded, because six decimal places of float noise on a curve range is not information.
		Out->SetNumberField(TEXT("fromValue"), FMath::RoundToDouble(MinValue * 1000.0) / 1000.0);
		Out->SetNumberField(TEXT("toValue"), FMath::RoundToDouble(MaxValue * 1000.0) / 1000.0);
		Out->SetNumberField(TEXT("lastKeyAt"), FMath::RoundToDouble(MaxTime * 1000.0) / 1000.0);
	}

	TSharedRef<FJsonObject> TrackBase(const FName& TrackName, const TCHAR* Kind)
	{
		TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("track"), TrackName.ToString());
		Entry->SetStringField(TEXT("kind"), Kind);
		return Entry;
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleReadTimeline(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) || Path.IsEmpty())
	{
		return MCPResponse::Fail(Result, TEXT("missing_param"),
			TEXT("path is required: the Blueprint holding the timeline, e.g. \"/Game/Player/BP_Player\"."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return MCPResponse::Fail(Result, TEXT("blueprint_not_found"), LoadError);
	}

	// Optional: one timeline by name. Without it, all of them - a Blueprint rarely has many, and
	// listing them is how a caller finds out the name to ask for.
	FString Wanted;
	Params->TryGetStringField(TEXT("timelineName"), Wanted);

	TArray<TSharedPtr<FJsonValue>> Timelines;
	TArray<FString> Available;

	for (UTimelineTemplate* Template : Blueprint->Timelines)
	{
		if (!Template)
		{
			continue;
		}
		// The variable name is what appears in the graph and what a person calls it. The template's
		// own object name carries a "_Template" suffix the editor never shows, and answering with
		// that would be a name the caller cannot use anywhere else.
		const FString Name = Template->GetVariableName().ToString();
		Available.Add(Name);
		if (!Wanted.IsEmpty() && !Name.Equals(Wanted, ESearchCase::IgnoreCase))
		{
			continue;
		}

		TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("name"), Name);
		Entry->SetNumberField(TEXT("lengthSeconds"), FMath::RoundToDouble(Template->TimelineLength * 1000.0) / 1000.0);
		Entry->SetStringField(TEXT("lengthMode"), LengthModeName(Template->LengthMode));
		Entry->SetBoolField(TEXT("autoPlay"), Template->bAutoPlay != 0);
		Entry->SetBoolField(TEXT("loop"), Template->bLoop != 0);
		// Worth stating even when false: a timeline that drives visible movement and is NOT
		// replicated is a multiplayer bug in waiting, and this is the only place that fact appears.
		Entry->SetBoolField(TEXT("replicated"), Template->bReplicated != 0);

		TArray<TSharedPtr<FJsonValue>> Tracks;
		for (const FTTFloatTrack& Track : Template->FloatTracks)
		{
			TSharedRef<FJsonObject> TrackEntry = TrackBase(Track.GetTrackName(), TEXT("float"));
			DescribeFloatCurve(TrackEntry, Track.CurveFloat, Track.bIsExternalCurve);
			Tracks.Add(MakeShared<FJsonValueObject>(TrackEntry));
		}
		for (const FTTVectorTrack& Track : Template->VectorTracks)
		{
			TSharedRef<FJsonObject> TrackEntry = TrackBase(Track.GetTrackName(), TEXT("vector"));
			if (Track.CurveVector && Track.bIsExternalCurve)
			{
				TrackEntry->SetStringField(TEXT("externalCurveAsset"), Track.CurveVector->GetPathName());
			}
			TrackEntry->SetNumberField(TEXT("keys"), Track.CurveVector ? Track.CurveVector->FloatCurves[0].GetNumKeys() : 0);
			Tracks.Add(MakeShared<FJsonValueObject>(TrackEntry));
		}
		for (const FTTLinearColorTrack& Track : Template->LinearColorTracks)
		{
			TSharedRef<FJsonObject> TrackEntry = TrackBase(Track.GetTrackName(), TEXT("linearColor"));
			if (Track.CurveLinearColor && Track.bIsExternalCurve)
			{
				TrackEntry->SetStringField(TEXT("externalCurveAsset"), Track.CurveLinearColor->GetPathName());
			}
			Tracks.Add(MakeShared<FJsonValueObject>(TrackEntry));
		}
		for (const FTTEventTrack& Track : Template->EventTracks)
		{
			TSharedRef<FJsonObject> TrackEntry = TrackBase(Track.GetTrackName(), TEXT("event"));
			// An event track fires an output pin at each key. The key count is how many times it
			// fires across the timeline, which is the thing a caller is actually asking about.
			TrackEntry->SetNumberField(TEXT("fires"), Track.CurveKeys ? Track.CurveKeys->FloatCurve.GetNumKeys() : 0);
			Tracks.Add(MakeShared<FJsonValueObject>(TrackEntry));
		}
		Entry->SetArrayField(TEXT("tracks"), Tracks);
		Entry->SetNumberField(TEXT("trackCount"), Tracks.Num());
		Timelines.Add(MakeShared<FJsonValueObject>(Entry));
	}

	if (Blueprint->Timelines.Num() == 0)
	{
		return MCPResponse::Fail(Result, TEXT("no_timelines"),
			FString::Printf(TEXT("\"%s\" has no timelines. list_blueprint_graphs shows what it does have."),
				*Blueprint->GetName()));
	}
	if (Timelines.Num() == 0)
	{
		return MCPResponse::Fail(Result, TEXT("timeline_not_found"),
			FString::Printf(TEXT("No timeline called \"%s\" on %s. It has: %s"),
				*Wanted, *Blueprint->GetName(), *FString::Join(Available, TEXT(", "))));
	}

	Result->SetStringField(TEXT("blueprint"), Blueprint->GetName());
	Result->SetArrayField(TEXT("timelines"), Timelines);
	Result->SetNumberField(TEXT("count"), Timelines.Num());
	return MCPResponse::Ok(Result);
}

namespace
{
	struct FTimelineTrackView
	{
		FTTTrackBase* Track = nullptr;
		UCurveBase* Curve = nullptr;
		const TCHAR* Kind = nullptr;
		bool bExternal = false;
	};

	FTimelineTrackView FindTimelineTrack(UTimelineTemplate& Timeline, FName Name)
	{
		for (auto& Track : Timeline.FloatTracks)
			if (Track.GetTrackName() == Name) return { &Track, Track.CurveFloat, TEXT("float"), Track.bIsExternalCurve };
		for (auto& Track : Timeline.VectorTracks)
			if (Track.GetTrackName() == Name) return { &Track, Track.CurveVector, TEXT("vector"), Track.bIsExternalCurve };
		for (auto& Track : Timeline.LinearColorTracks)
			if (Track.GetTrackName() == Name) return { &Track, Track.CurveLinearColor, TEXT("linearColor"), Track.bIsExternalCurve };
		for (auto& Track : Timeline.EventTracks)
			if (Track.GetTrackName() == Name) return { &Track, Track.CurveKeys, TEXT("event"), Track.bIsExternalCurve };
		return {};
	}

	TArray<FRichCurve*> TimelineCurves(UCurveBase* Curve)
	{
		if (auto* Float = Cast<UCurveFloat>(Curve)) return { &Float->FloatCurve };
		if (auto* Vector = Cast<UCurveVector>(Curve))
			return { &Vector->FloatCurves[0], &Vector->FloatCurves[1], &Vector->FloatCurves[2] };
		if (auto* Color = Cast<UCurveLinearColor>(Curve))
			return { &Color->FloatCurves[0], &Color->FloatCurves[1], &Color->FloatCurves[2], &Color->FloatCurves[3] };
		return {};
	}

	TSharedRef<FJsonObject> InspectTimeline(UTimelineTemplate& Timeline, FName SelectedTrack)
	{
		const auto Result = MakeShared<FJsonObject>();
		Result->SetStringField(TEXT("timeline"), Timeline.GetVariableName().ToString());
		Result->SetNumberField(TEXT("lengthSeconds"), Timeline.TimelineLength);
		Result->SetStringField(TEXT("lengthMode"), LengthModeName(Timeline.LengthMode));
		Result->SetBoolField(TEXT("loop"), Timeline.bLoop);
		Result->SetBoolField(TEXT("autoPlay"), Timeline.bAutoPlay);
		Result->SetBoolField(TEXT("replicated"), Timeline.bReplicated);
		Result->SetBoolField(TEXT("ignoreTimeDilation"), Timeline.bIgnoreTimeDilation);
		TArray<TSharedPtr<FJsonValue>> Tracks;
		const auto Add = [&](const auto& Array)
		{
			for (const auto& Entry : Array)
			{
				const FName Name = Entry.GetTrackName();
				if (!SelectedTrack.IsNone() && Name != SelectedTrack) continue;
				const auto View = FindTimelineTrack(Timeline, Name);
				const auto Track = TrackBase(Name, View.Kind);
				if (View.Curve && View.bExternal) Track->SetStringField(TEXT("externalCurveAsset"), View.Curve->GetPathName());
				TArray<TSharedPtr<FJsonValue>> Channels;
				if (View.Curve && !SelectedTrack.IsNone())
				{
					const auto Curves = TimelineCurves(View.Curve);
					for (int32 Index = 0; Index < Curves.Num(); ++Index)
					{
						const auto Curve = MakeShared<FJsonObject>();
						Curve->SetNumberField(TEXT("channel"), Index);
						TArray<TSharedPtr<FJsonValue>> Keys;
						for (const auto& Key : Curves[Index]->GetConstRefOfKeys())
						{
							const auto Record = MakeShared<FJsonObject>();
							Record->SetNumberField(TEXT("time"), Key.Time);
							Record->SetNumberField(TEXT("value"), Key.Value);
							const TCHAR* Interp = Key.InterpMode == RCIM_Constant ? TEXT("constant")
								: Key.InterpMode == RCIM_Cubic ? TEXT("cubic") : TEXT("linear");
							Record->SetStringField(TEXT("interpolation"), Interp);
							Record->SetNumberField(TEXT("arriveTangent"), Key.ArriveTangent);
							Record->SetNumberField(TEXT("leaveTangent"), Key.LeaveTangent);
							Keys.Add(MakeShared<FJsonValueObject>(Record));
						}
						Curve->SetArrayField(TEXT("keys"), MoveTemp(Keys));
						Channels.Add(MakeShared<FJsonValueObject>(Curve));
					}
				}
				if (!SelectedTrack.IsNone()) Track->SetArrayField(TEXT("channels"), MoveTemp(Channels));
				Tracks.Add(MakeShared<FJsonValueObject>(Track));
			}
		};
		Add(Timeline.FloatTracks);
		Add(Timeline.VectorTracks);
		Add(Timeline.LinearColorTracks);
		Add(Timeline.EventTracks);
		Result->SetArrayField(TEXT("tracks"), MoveTemp(Tracks));
		return Result;
	}

	bool HasTimelineLinks(const UK2Node_Timeline* Node, FName Track = NAME_None)
	{
		return Node && Node->Pins.ContainsByPredicate([Track](const UEdGraphPin* Pin)
		{
			return Pin && (Track.IsNone() || Track == Pin->PinName) && !Pin->LinkedTo.IsEmpty();
		});
	}

	template <typename TrackType, typename CurveType>
	void AddTimelineTrack(UTimelineTemplate& Timeline, TArray<TrackType>& Tracks, int32 Kind,
		FName Name, TObjectPtr<CurveType> TrackType::* Member, CurveType* External)
	{
		const int32 Index = Tracks.Num();
		auto& Track = Tracks.AddDefaulted_GetRef();
		Track.SetTrackName(Name, &Timeline);
		Track.*Member = External ? External : NewObject<CurveType>(&Timeline, NAME_None, RF_Transactional);
		Track.bIsExternalCurve = External != nullptr;
		Timeline.AddDisplayTrack(FTTTrackId(Kind, Index));
	}

	template <typename TrackType>
	void RemoveTimelineTrack(UTimelineTemplate& Timeline, TArray<TrackType>& Tracks, int32 Kind, FName Name)
	{
		const int32 TrackIndex = Tracks.IndexOfByPredicate([Name](const auto& Entry) { return Entry.GetTrackName() == Name; });
		if (TrackIndex == INDEX_NONE) return;
		for (int32 Index = 0; Index < Timeline.GetNumDisplayTracks(); ++Index)
		{
			const FTTTrackId Track = Timeline.GetDisplayTrackId(Index);
			if (Track.TrackType != Kind || Track.TrackIndex != TrackIndex) continue;
			Timeline.RemoveDisplayTrack(Index);
			break;
		}
		Tracks.RemoveAt(TrackIndex);
	}

	bool EditTimelineStep(UTimelineTemplate& Timeline, UK2Node_Timeline* Node, const FJsonObject& Step, bool& bReconstruct, FString& Error)
	{
		FString Action;
		Step.TryGetStringField(TEXT("op"), Action);
		if (Action == TEXT("settings"))
		{
			double Seconds;
			if (Step.TryGetNumberField(TEXT("lengthSeconds"), Seconds))
			{
				if (!FMath::IsFinite(Seconds) || Seconds < 0 || Seconds > MAX_flt)
				{
					Error = TEXT("Timeline length must be nonnegative and finite");
					return false;
				}
				Timeline.TimelineLength = Seconds;
			}
			FString Mode;
			if (Step.TryGetStringField(TEXT("lengthMode"), Mode))
			{
				if (Mode != TEXT("fixed") && Mode != TEXT("lastKeyFrame"))
				{
					Error = TEXT("Use fixed or lastKeyFrame");
					return false;
				}
				Timeline.LengthMode = Mode == TEXT("fixed") ? TL_TimelineLength : TL_LastKeyFrame;
			}
			bool bFlag;
			if (Step.TryGetBoolField(TEXT("loop"), bFlag)) Timeline.bLoop = bFlag;
			if (Step.TryGetBoolField(TEXT("autoPlay"), bFlag)) Timeline.bAutoPlay = bFlag;
			if (Step.TryGetBoolField(TEXT("replicated"), bFlag)) Timeline.bReplicated = bFlag;
			if (Step.TryGetBoolField(TEXT("ignoreTimeDilation"), bFlag)) Timeline.bIgnoreTimeDilation = bFlag;
			return true;
		}

		FString TrackString;
		Step.TryGetStringField(TEXT("track"), TrackString);
		const FName Track(*TrackString);
		const auto View = FindTimelineTrack(Timeline, Track);
		if (Action == TEXT("add-track"))
		{
			if (Track.IsNone() || View.Track || !Timeline.IsNewTrackNameValid(Track))
			{
				Error = TEXT("Provide a unique Timeline track name");
				return false;
			}
			FString Kind, ExternalPath;
			Step.TryGetStringField(TEXT("kind"), Kind);
			Step.TryGetStringField(TEXT("curve"), ExternalPath);
			UCurveBase* External = ExternalPath.IsEmpty() ? nullptr : LoadObject<UCurveBase>(nullptr, *ExternalPath);
			if (Kind == TEXT("float") && (ExternalPath.IsEmpty() || Cast<UCurveFloat>(External)))
				AddTimelineTrack(Timeline, Timeline.FloatTracks, FTTTrackBase::TT_FloatInterp, Track, &FTTFloatTrack::CurveFloat, Cast<UCurveFloat>(External));
			else if (Kind == TEXT("event") && (ExternalPath.IsEmpty() || Cast<UCurveFloat>(External)))
				AddTimelineTrack(Timeline, Timeline.EventTracks, FTTTrackBase::TT_Event, Track, &FTTEventTrack::CurveKeys, Cast<UCurveFloat>(External));
			else if (Kind == TEXT("vector") && (ExternalPath.IsEmpty() || Cast<UCurveVector>(External)))
				AddTimelineTrack(Timeline, Timeline.VectorTracks, FTTTrackBase::TT_VectorInterp, Track, &FTTVectorTrack::CurveVector, Cast<UCurveVector>(External));
			else if (Kind == TEXT("linearColor") && (ExternalPath.IsEmpty() || Cast<UCurveLinearColor>(External)))
				AddTimelineTrack(Timeline, Timeline.LinearColorTracks, FTTTrackBase::TT_LinearColorInterp,
					Track, &FTTLinearColorTrack::CurveLinearColor, Cast<UCurveLinearColor>(External));
			else
			{
				Error = TEXT("Track type and external curve class must match");
				return false;
			}
			bReconstruct = true;
			return true;
		}
		if (!View.Track)
		{
			Error = TEXT("Timeline track not found: ") + TrackString;
			return false;
		}
		if (Action == TEXT("remove-track"))
		{
			bool bDisconnect = false;
			Step.TryGetBoolField(TEXT("disconnect"), bDisconnect);
			if (!bDisconnect && HasTimelineLinks(Node, Track))
			{
				Error = TEXT("The track is wired. Pass disconnect to remove those connections");
				return false;
			}
			if (Node)
			{
				Node->Modify();
				if (auto* Pin = Node->FindPin(Track, EGPD_Output))
				{
					Node->GetSchema()->BreakPinLinks(*Pin, true);
				}
			}
			RemoveTimelineTrack(Timeline, Timeline.FloatTracks, FTTTrackBase::TT_FloatInterp, Track);
			RemoveTimelineTrack(Timeline, Timeline.VectorTracks, FTTTrackBase::TT_VectorInterp, Track);
			RemoveTimelineTrack(Timeline, Timeline.LinearColorTracks, FTTTrackBase::TT_LinearColorInterp, Track);
			RemoveTimelineTrack(Timeline, Timeline.EventTracks, FTTTrackBase::TT_Event, Track);
			bReconstruct = true;
			return true;
		}
		if (Action != TEXT("set-key") && Action != TEXT("remove-key"))
		{
			Error = TEXT("Unknown Timeline step");
			return false;
		}
		if (!View.Curve || View.bExternal)
		{
			Error = TEXT("Edit embedded curves here. A shared curve is a separate asset");
			return false;
		}
		int32 Channel = 0;
		double Time = 0, Value = 0;
		Step.TryGetNumberField(TEXT("channel"), Channel);
		const auto Curves = TimelineCurves(View.Curve);
		if (!Curves.IsValidIndex(Channel) || !Step.TryGetNumberField(TEXT("time"), Time) || !FMath::IsFinite(Time)
			|| Time < 0 || Time > MAX_flt)
		{
			Error = TEXT("Provide a valid channel and nonnegative key time");
			return false;
		}
		View.Curve->SetFlags(RF_Transactional);
		View.Curve->Modify();
		auto& Curve = *Curves[Channel];
		if (Action == TEXT("remove-key"))
		{
			const auto Key = Curve.FindKey(Time, KINDA_SMALL_NUMBER);
			if (Key != FKeyHandle::Invalid()) Curve.DeleteKey(Key);
			return true;
		}
		if ((FCString::Strcmp(View.Kind, TEXT("event")) != 0 && !Step.TryGetNumberField(TEXT("value"), Value))
			|| !FMath::IsFinite(Value) || FMath::Abs(Value) > MAX_flt)
		{
			Error = TEXT("A value track requires a finite key value");
			return false;
		}
		const auto Key = Curve.UpdateOrAddKey(Time, Value);
		FString Interpolation;
		if (Step.TryGetStringField(TEXT("interpolation"), Interpolation))
		{
			if (Interpolation == TEXT("linear")) Curve.SetKeyInterpMode(Key, RCIM_Linear);
			else if (Interpolation == TEXT("constant")) Curve.SetKeyInterpMode(Key, RCIM_Constant);
			else if (Interpolation == TEXT("cubic")) Curve.SetKeyInterpMode(Key, RCIM_Cubic);
			else
			{
				Error = TEXT("Use linear, constant or cubic interpolation");
				return false;
			}
		}
		return true;
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleBlueprintTimeline(const TSharedPtr<FJsonObject>& Params)
{
	FString Path, Action, Name, Error;
	if (!Params || !Params->TryGetStringField(TEXT("path"), Path) || !Params->TryGetStringField(TEXT("action"), Action)
		|| !Params->TryGetStringField(TEXT("timeline"), Name) || FName(*Name).IsNone())
		return MCPResponse::Error(TEXT("invalid_timeline: provide path, timeline and action"));
	auto* Blueprint = LoadBlueprintByPath(Path, Error);
	if (!Blueprint) return MCPResponse::Error(Error);
	auto* Timeline = Blueprint->FindTimelineTemplateByVariableName(FName(*Name));
	FString Selected;
	Params->TryGetStringField(TEXT("track"), Selected);
	const FName Track(*Selected);
	if (Action == TEXT("inspect"))
	{
		if (!Timeline) return MCPResponse::Error(TEXT("timeline_not_found: ") + Name);
		if (!Track.IsNone() && !FindTimelineTrack(*Timeline, Track).Track)
			return MCPResponse::Error(TEXT("timeline_track_not_found: ") + Selected);
		return MCPResponse::Ok(InspectTimeline(*Timeline, Track));
	}
	if (Action != TEXT("create") && Action != TEXT("remove") && Action != TEXT("edit"))
		return MCPResponse::Error(TEXT("invalid_timeline_action"));
	if ((Action == TEXT("create") && Timeline) || (Action != TEXT("create") && !Timeline))
		return MCPResponse::Error(TEXT("timeline_exists_or_missing: ") + Name);

	FMCPBlueprintEdit Edit;
	if (!Edit.Begin(NSLOCTEXT("K2Workbench", "BlueprintTimeline", "MCP: Edit Blueprint Timeline")))
		return MCPResponse::Error(TEXT("blueprint_not_editable: finish PIE and other transactions first"));
	Edit.Modify(*Blueprint);
	const auto Result = MakeShared<FJsonObject>();
	UK2Node_Timeline* Node = Timeline ? FBlueprintEditorUtils::FindNodeForTimeline(Blueprint, Timeline) : nullptr;
	if (Timeline) Result->SetObjectField(TEXT("before"), InspectTimeline(*Timeline, Track));

	if (Action == TEXT("create"))
	{
		FString GraphName = TEXT("EventGraph");
		Params->TryGetStringField(TEXT("graph"), GraphName);
		UEdGraph* Graph = FindGraphByName(Blueprint, GraphName, Error);
		FKismetNameValidator Validator(Blueprint);
		if (!Graph || !Blueprint->UbergraphPages.Contains(Graph) || !Blueprint->GeneratedClass
			|| Validator.IsValid(Name) != EValidatorResult::Ok)
		{
			Error = TEXT("Create a Timeline in an event graph with a unique, valid member name");
		}
		else if ((Timeline = FBlueprintEditorUtils::AddNewTimeline(Blueprint, FName(*Name))) != nullptr)
		{
			Graph->Modify();
			Node = NewObject<UK2Node_Timeline>(Graph, NAME_None, RF_Transactional);
			Node->TimelineName = FName(*Name);
			Node->TimelineGuid = Timeline->TimelineGuid;
			Node->CreateNewGuid();
			Params->TryGetNumberField(TEXT("x"), Node->NodePosX);
			Params->TryGetNumberField(TEXT("y"), Node->NodePosY);
			Graph->AddNode(Node, false, false);
			Node->AllocateDefaultPins();
			Graph->NotifyGraphChanged();
		}
		else Error = TEXT("Unreal could not allocate the Timeline");
	}
	else if (Action == TEXT("remove"))
	{
		bool bDisconnect = false;
		Params->TryGetBoolField(TEXT("disconnect"), bDisconnect);
		if (!bDisconnect && HasTimelineLinks(Node)) Error = TEXT("The Timeline is wired. Pass disconnect to remove it");
		else
		{
			Timeline->SetFlags(RF_Transactional);
			Timeline->Modify();
			if (Node)
			{
				Node->SetFlags(RF_Transactional);
				Node->Modify();
				FBlueprintEditorUtils::RemoveNode(Blueprint, Node, true);
			}
			else FBlueprintEditorUtils::RemoveTimeline(Blueprint, Timeline, true);
			Timeline = nullptr;
		}
	}

	const TArray<TSharedPtr<FJsonValue>>* Steps = nullptr;
	bool bReconstruct = false;
	if (Timeline && Error.IsEmpty() && Params->TryGetArrayField(TEXT("steps"), Steps))
	{
		Timeline->SetFlags(RF_Transactional);
		Timeline->Modify();
		for (int32 Index = 0; Index < Steps->Num(); ++Index)
		{
			const TSharedPtr<FJsonObject>* Step = nullptr;
			if (!(*Steps)[Index]->TryGetObject(Step) || !EditTimelineStep(*Timeline, Node, **Step, bReconstruct, Error))
			{
				if (Error.IsEmpty()) Error = TEXT("Timeline steps must be objects");
				Result->SetNumberField(TEXT("failedStep"), Index + 1);
				break;
			}
		}
	}
	if (Error.IsEmpty())
	{
		if (Node && Timeline && bReconstruct)
		{
			Node->Modify();
			Node->ReconstructNode();
		}
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
		FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipSave | EBlueprintCompileOptions::SkipGarbageCollection);
		if (Blueprint->Status == BS_Error) Error = TEXT("Blueprint failed to compile after the Timeline edit");
		else if (auto* Updated = Blueprint->FindTimelineTemplateByVariableName(FName(*Name)))
			Result->SetObjectField(TEXT("after"), InspectTimeline(*Updated, Track));
	}
	bool bPreview = true;
	Params->TryGetBoolField(TEXT("preview"), bPreview);
	if (bPreview || !Error.IsEmpty())
	{
		const bool bRestored = Edit.RollBack();
		Result->SetBoolField(TEXT("rolledBack"), bRestored);
		if (!bRestored || !Error.IsEmpty()) return MCPResponse::Fail(Result, TEXT("timeline_edit_failed"), Error);
	}
	else Edit.Commit();
	Result->SetBoolField(TEXT("saved"), false);
	return MCPResponse::Ok(Result);
}
