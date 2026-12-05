#include "MCPPieInput.h"

#include "Containers/Ticker.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/SlateUser.h"
#include "GameFramework/PlayerController.h"
#include "GenericPlatform/GenericPlatformInputDeviceMapper.h"
#include "InputKeyEventArgs.h"
#include "Input/HittestGrid.h"
#include "Layout/WidgetPath.h"
#include "MCPCommandHandler.h"
#include "MCPResponse.h"
#include "Misc/EngineVersionComparison.h"
#include "Slate/SceneViewport.h"
#include "Slate/SGameLayerManager.h"
#include "UnrealEngine.h"
#include "ViewportClient.h"
#include "Widgets/SViewport.h"
#include "Widgets/SWindow.h"

namespace
{
enum class ESurface : uint8 { Game, UI };
enum class EKind : uint8 { Set, Move, Wait, Down, Up };
constexpr uint32 VirtualPointerIndex = 0;
constexpr int32 K2SlateVirtualUser = 16749;
constexpr double MaxRunMs = 600000;

#if !UE_VERSION_OLDER_THAN(5, 8, 0)
// The engine exposes no cache-only setter. Swapping the client in 5.8 would detach
// its Slate game layer, so bind the exported cache update with a checked signature.
using FUpdateViewportCursor = void (FSceneViewport::*)(const FGeometry&, const FPointerEvent&, bool);

struct FViewportCursorCache
{
	friend FUpdateViewportCursor UpdateViewportCursor(FViewportCursorCache);
};

template <FUpdateViewportCursor Update>
struct TViewportCursorCache
{
	friend FUpdateViewportCursor UpdateViewportCursor(FViewportCursorCache) { return Update; }
};

template struct TViewportCursorCache<&FSceneViewport::UpdateCachedCursorPos>;
#endif

struct FInputStep
{
	EKind Kind;
	ESurface Surface;
	int32 Index;
	double Ms = 0;
	FVector2D Position = FVector2D::ZeroVector;
	FKey Key;
	bool bRelative = false;
	bool bLastInAction = true;
};

bool ParseSurface(const FJsonObject& Object, ESurface& Surface)
{
	if (!Object.HasField(TEXT("target"))) return true;
	FString Name;
	if (!Object.TryGetStringField(TEXT("target"), Name)) return false;
	if (Name == TEXT("game")) { Surface = ESurface::Game; return true; }
	if (Name == TEXT("ui")) { Surface = ESurface::UI; return true; }
	return false;
}

bool PositionFields(const FJsonObject& Object, const TCHAR* X, const TCHAR* Y, FVector2D& Position)
{
	return Object.TryGetNumberField(X, Position.X) && Object.TryGetNumberField(Y, Position.Y)
		&& FMath::IsFinite(Position.X) && FMath::IsFinite(Position.Y)
		&& FMath::Abs(Position.X) <= 1000000 && FMath::Abs(Position.Y) <= 1000000;
}

bool ParseAction(const FJsonObject& Action, int32 Index, ESurface Target, TArray<FInputStep>& Out, FString& Why)
{
	FString Op;
	double Ms = 0;
	if (!Action.TryGetStringField(TEXT("op"), Op) || !ParseSurface(Action, Target)
		|| (Action.HasField(TEXT("ms")) && (!Action.TryGetNumberField(TEXT("ms"), Ms)
			|| !FMath::IsFinite(Ms) || Ms < 0 || Ms > MaxRunMs)))
	{
		Why = TEXT("Invalid op, target or duration.");
		return false;
	}
	if (Op == TEXT("wait"))
	{
		Out.Add({EKind::Wait, Target, Index, Ms});
		return true;
	}
	if (Op == TEXT("set") || Op == TEXT("move") || Op == TEXT("moveBy"))
	{
		FInputStep Step{Op == TEXT("set") ? EKind::Set : EKind::Move, Target, Index, Ms};
		Step.bRelative = Op == TEXT("moveBy");
		if (!PositionFields(Action, Step.bRelative ? TEXT("dx") : TEXT("x"), Step.bRelative ? TEXT("dy") : TEXT("y"), Step.Position))
		{
			Why = TEXT("Provide both coordinates.");
			return false;
		}
		Out.Add(Step);
		return true;
	}
	const bool bClick = Op == TEXT("click");
	const bool bPress = bClick || Op == TEXT("press");
	const bool bDown = Op == TEXT("down");
	if (!bPress && !bDown && Op != TEXT("up"))
	{
		Why = TEXT("Use set, move, moveBy, click, press, down, up or wait.");
		return false;
	}
	FString Name;
	const bool bHasKey = Action.TryGetStringField(TEXT("key"), Name);
	const FKey Key = bClick && !bHasKey ? EKeys::LeftMouseButton : FKey(FName(*Name, FNAME_Find));
	if (!Key.IsValid() || Key.IsAnalog() || Key == EKeys::AnyKey || (bClick && !Key.IsMouseButton()))
	{
		Why = TEXT("Use a named digital key, or a mouse button for click.");
		return false;
	}
	if (bClick && (Action.HasField(TEXT("x")) || Action.HasField(TEXT("y"))))
	{
		FInputStep Move{EKind::Set, Target, Index};
		if (!PositionFields(Action, TEXT("x"), TEXT("y"), Move.Position))
		{
			Why = TEXT("Provide both click coordinates.");
			return false;
		}
		Move.bLastInAction = false;
		Out.Add(Move);
	}
	FInputStep KeyStep{bPress || bDown ? EKind::Down : EKind::Up, Target, Index};
	KeyStep.Key = Key;
	KeyStep.bLastInAction = !bPress;
	Out.Add(KeyStep);
	if (bPress)
	{
		FInputStep Wait{EKind::Wait, Target, Index, Action.HasField(TEXT("ms")) ? FMath::Max(1.0, Ms) : 32.0};
		Wait.bLastInAction = false;
		Out.Add(Wait);
		KeyStep.Kind = EKind::Up;
		KeyStep.bLastInAction = true;
		Out.Add(KeyStep);
	}
	return true;
}

FString RoleOf(const FWorldContext& Context)
{
	return Context.World()->GetNetMode() == NM_Client
		? FString::Printf(TEXT("Client%d"), FMath::Max(0, Context.PIEInstance - 1)) : FString(TEXT("Authority"));
}

struct FTarget
{
	TWeakObjectPtr<APlayerController> Player;
	TWeakObjectPtr<UGameViewportClient> Client;
	FString Role;

	FSceneViewport* Viewport() const
	{
		UGameViewportClient* LocalClient = Client.Get();
		const APlayerController* LocalPlayer = Player.Get();
		if (!LocalClient || !LocalPlayer || !LocalPlayer->GetWorld() || LocalPlayer->GetWorld()->bIsTearingDown)
			return nullptr;
		FSceneViewport* Scene = LocalClient->GetGameViewport();
		return Scene && Scene->GetClient() == LocalClient ? Scene : nullptr;
	}
};

TArray<FTarget> FindTargets(const FString& Role)
{
	TArray<FTarget> Result;
	if (!GEngine) return Result;
	for (const FWorldContext& Context : GEngine->GetWorldContexts())
	{
		UWorld* World = Context.World();
		if (!World || Context.WorldType != EWorldType::PIE || !World->HasBegunPlay()) continue;
		const FString WorldRole = RoleOf(Context);
		if (!Role.IsEmpty() && !Role.Equals(WorldRole, ESearchCase::IgnoreCase)) continue;
		for (auto It = World->GetPlayerControllerIterator(); It; ++It)
		{
			APlayerController* PC = It->Get();
			ULocalPlayer* Local = PC ? PC->GetLocalPlayer() : nullptr;
			if (Local && Local->ViewportClient)
			{
				FTarget Target{PC, Local->ViewportClient, WorldRole};
				if (Target.Viewport()) Result.Add(MoveTemp(Target));
			}
		}
	}
	return Result;
}

class FVirtualInputRun
{
public:
	FTarget Target;
	TArray<FInputStep> Steps;
	FString Id = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	FString State = TEXT("running");
	FString Failure;
	FVector2D Position;
	FVector2D MoveFrom;
	FVector2D MoveTo;
	double StartedAt = FPlatformTime::Seconds();
	double StepStartedAt = 0;
	double FinishedAt = 0;
	int32 Next = 0;
	int32 Completed = 0;
	int32 ActionCount = 0;
	int32 UnhandledUi = 0;
	TMap<FKey, ESurface> HeldKeys;
	TSet<FKey> MouseButtons;
	TSharedPtr<FSlateVirtualUserHandle> UiUser;
	FWeakWidgetPath Hovered;

	TSharedRef<FJsonObject> Receipt() const
	{
		const auto Result = MakeShared<FJsonObject>();
		Result->SetStringField(TEXT("id"), Id);
		Result->SetStringField(TEXT("state"), State);
		Result->SetStringField(TEXT("role"), Target.Role);
		Result->SetNumberField(TEXT("completed"), Completed);
		Result->SetNumberField(TEXT("steps"), ActionCount);
		Result->SetArrayField(TEXT("mouse"), { MakeShared<FJsonValueNumber>(Position.X), MakeShared<FJsonValueNumber>(Position.Y) });
		const double End = FinishedAt > 0 ? FinishedAt : FPlatformTime::Seconds();
		Result->SetNumberField(TEXT("ms"), FMath::RoundToInt64((End - StartedAt) * 1000));
		if (UnhandledUi) Result->SetNumberField(TEXT("unhandledUi"), UnhandledUi);
		if (!Failure.IsEmpty())
		{
			Result->SetStringField(TEXT("reason"), Failure);
			if (Steps.IsValidIndex(Next)) Result->SetNumberField(TEXT("step"), Steps[Next].Index + 1);
		}
		return Result;
	}

	FInputDeviceId GameDevice() const
	{
		return Target.Player.IsValid()
			? IPlatformInputDeviceMapper::Get().GetPrimaryInputDeviceForUser(Target.Player->GetPlatformUserId())
			: IPlatformInputDeviceMapper::Get().GetDefaultInputDevice();
	}

	FModifierKeysState Modifiers() const
	{
		return FModifierKeysState(HeldKeys.Contains(EKeys::LeftShift), HeldKeys.Contains(EKeys::RightShift),
			HeldKeys.Contains(EKeys::LeftControl), HeldKeys.Contains(EKeys::RightControl),
			HeldKeys.Contains(EKeys::LeftAlt), HeldKeys.Contains(EKeys::RightAlt),
			HeldKeys.Contains(EKeys::LeftCommand), HeldKeys.Contains(EKeys::RightCommand), false);
	}

	FVector2D Absolute(const FSceneViewport& Viewport, const FGeometry& Geometry, FVector2D Point) const
	{
#if UE_VERSION_OLDER_THAN(5, 8, 0)
		return Geometry.LocalToAbsolute(Point / Geometry.Scale);
#else
		const FVector2D PixelScale = UE::Slate::Viewport::GetViewportLocalToPixelScale(Geometry, FVector2D(Viewport.GetSizeXY()));
		return Geometry.LocalToAbsolute(Point / PixelScale);
#endif
	}

	void SetViewportCursor(FSceneViewport& Viewport)
	{
		const FGeometry& Geometry = Viewport.GetCachedGeometry();
		const FVector2D AbsolutePosition = Absolute(Viewport, Geometry, Position);
		const FPointerEvent Event(IPlatformInputDeviceMapper::Get().GetDefaultInputDevice(), VirtualPointerIndex,
			AbsolutePosition, AbsolutePosition, MouseButtons, EKeys::Invalid, 0.f, Modifiers());
		// OnMouseEnter updates the viewport cache. Suppress the client callback to avoid
		// changes to the hardware cursor or touch emulation during synthetic input.
#if UE_VERSION_OLDER_THAN(5, 8, 0)
		FViewportClient CacheOnly;
		FViewportClient* Previous = Viewport.GetClient();
		Viewport.SetViewportClient(&CacheOnly);
		Viewport.OnMouseEnter(Geometry, Event);
		Viewport.SetViewportClient(Previous);
#else
		(Viewport.*UpdateViewportCursor(FViewportCursorCache{}))(Geometry, Event, false);
#endif
	}

	TSharedPtr<FSlateUser> GetUiUser()
	{
		if (!FSlateApplication::IsInitialized()) return nullptr;
		FSlateApplication& Slate = FSlateApplication::Get();
		if (!UiUser.IsValid()) UiUser = Slate.FindOrCreateVirtualUser(K2SlateVirtualUser);
		const auto User = Slate.GetUser(UiUser->GetUserIndex());
		return User && User->IsVirtualUser() ? User : nullptr;
	}

	bool IsUiRoot(const SWidget& Widget) const
	{
		// In embedded PIE the game layer and scene viewport are siblings. Match the
		// viewport client's actual layer so editor chrome never receives the events.
		const auto* Client = Target.Client.Get();
		static const FName LayerType(TEXT("SGameLayerManager"));
		return Client && Widget.GetType() == LayerType
			&& Client->GetGameLayerManager().Get() == static_cast<const SGameLayerManager*>(&Widget);
	}

	const SWidget* UiRoot(const FWidgetPath& Path) const
	{
		for (int32 Index = Path.Widgets.Num() - 1; Index >= 0; --Index)
		{
			const SWidget& Widget = Path.Widgets[Index].Widget.Get();
			if (IsUiRoot(Widget)) return &Widget;
		}
		return nullptr;
	}

	FWidgetPath HitPath(FVector2D Point) const
	{
		auto* Client = Target.Client.Get();
		const TSharedPtr<SWindow> Window = Client ? Client->GetWindow() : nullptr;
		if (!Window || !Window->IsVisible() || Window->IsWindowMinimized()
			|| !Window->IsScreenspaceMouseWithin(Point)) return {};
		// Slate paints player-owned widgets with the local player's hit-test index.
		// Event delivery below still uses the separate virtual user.
		const int32 UserIndex = FSlateApplication::Get().GetUserIndexForController(Target.Player->GetLocalPlayer()->GetControllerId());
		return FWidgetPath(Window->GetHittestGrid().GetBubblePath(Point, 0.f, false, UserIndex));
	}

	void ApplyUiReply(const FReply& Reply, const FWidgetPath& Path, const SWidget& Root, FSlateUser& User)
	{
		// Only the virtual user's capture and focus are meaningful for this input. Replies
		// requesting OS locking, warping, high precision mouse or all-user focus are not routed.
		if (Reply.ShouldReleaseMouse()) User.ReleaseCapture(VirtualPointerIndex);
		if (const auto Capture = Reply.GetMouseCaptor(); Capture && Capture.Get() != &Root && Path.ContainsWidget(Capture.Get()))
			User.SetPointerCaptor(VirtualPointerIndex, Capture.ToSharedRef(), Path);
		if (Reply.ShouldReleaseUserFocus()) User.ClearFocus(Reply.GetFocusCause());
		if (const auto Focus = Reply.GetUserFocusRecepient(); Focus && Focus.Get() != &Root && Path.ContainsWidget(Focus.Get()))
			User.SetFocus(Focus.ToSharedRef(), Reply.GetFocusCause());
	}

	bool UiPointer(FSceneViewport& Viewport, const FVector2D& Old, const FKey& Button, EKind Kind)
	{
		const auto User = GetUiUser();
		if (!User) return false;
		const FGeometry& Geometry = Viewport.GetCachedGeometry();
		const FVector2D Current = Absolute(Viewport, Geometry, Position);
		const FPointerEvent Event(User->GetUserIndex(), VirtualPointerIndex, Current, Absolute(Viewport, Geometry, Old),
			MouseButtons, Button, 0.f, Modifiers());
		User->SetPointerPosition(VirtualPointerIndex, Current);
		const FWidgetPath Hit = HitPath(Current);
		const SWidget* HitRoot = UiRoot(Hit);
		const FWidgetPath Previous = Hovered.ToWidgetPath();
		if (const SWidget* PreviousRoot = UiRoot(Previous))
		{
			for (int32 Index = Previous.Widgets.Num() - 1; Index >= 0; --Index)
			{
				const auto& Widget = Previous.Widgets[Index].Widget;
				if (&Widget.Get() == PreviousRoot) break;
				if (!Hit.ContainsWidget(&Widget.Get())) Widget->OnMouseLeave(Event);
			}
		}
		bool bUnderViewport = false;
		for (int32 Index = 0; Index < Hit.Widgets.Num(); ++Index)
		{
			const FArrangedWidget& Widget = Hit.Widgets[Index];
			if (&Widget.Widget.Get() == HitRoot) { bUnderViewport = true; continue; }
			if (bUnderViewport && !Previous.ContainsWidget(&Widget.Widget.Get())) Widget.Widget->OnMouseEnter(Widget.Geometry, Event);
		}
		Hovered = HitRoot ? FWeakWidgetPath(Hit) : FWeakWidgetPath();

		const bool bCaptured = User->HasCapture(VirtualPointerIndex);
		const FWidgetPath Route = bCaptured
			? User->GetCaptorPath(VirtualPointerIndex, FWeakWidgetPath::EInterruptedPathHandling::ReturnInvalid, &Event)
			: Hit;
		const SWidget* Root = bCaptured ? UiRoot(Route) : HitRoot;
		if (!Root) return Kind == EKind::Move;
		if (Kind == EKind::Down)
		{
			bool bInside = false;
			for (int32 Index = 0; Index < Route.Widgets.Num(); ++Index)
			{
				const FArrangedWidget& Widget = Route.Widgets[Index];
				if (&Widget.Widget.Get() == Root) { bInside = true; continue; }
				if (!bInside) continue;
				const FReply Reply = Widget.Widget->OnPreviewMouseButtonDown(Widget.Geometry, Event);
				if (Reply.IsEventHandled()) { ApplyUiReply(Reply, Route, *Root, *User); return true; }
			}
		}
		for (int32 Index = Route.Widgets.Num() - 1; Index >= 0; --Index)
		{
			const FArrangedWidget& Widget = Route.Widgets[Index];
			if (&Widget.Widget.Get() == Root) break;
			const FReply Reply = Kind == EKind::Move ? Widget.Widget->OnMouseMove(Widget.Geometry, Event)
				: Kind == EKind::Down ? Widget.Widget->OnMouseButtonDown(Widget.Geometry, Event)
				: Widget.Widget->OnMouseButtonUp(Widget.Geometry, Event);
			if (Kind == EKind::Down && Widget.Widget->SupportsKeyboardFocus() && !Reply.GetUserFocusRecepient())
			{
				User->SetFocus(Widget.Widget, EFocusCause::Mouse);
			}
			if (Reply.IsEventHandled()) { ApplyUiReply(Reply, Route, *Root, *User); return true; }
			if (bCaptured) break;
		}
		return Kind == EKind::Move;
	}

	bool UiKey(FSceneViewport& Viewport, const FKey& Key, bool bDown)
	{
		const auto User = GetUiUser();
		if (!User) return false;
		FWidgetPath Focus;
		if (const auto Focused = User->GetFocusedWidget())
			FSlateApplication::Get().GeneratePathToWidgetUnchecked(Focused.ToSharedRef(), Focus);
		const FWidgetPath Route = UiRoot(Focus) ? Focus
			: HitPath(Absolute(Viewport, Viewport.GetCachedGeometry(), Position));
		const SWidget* Root = UiRoot(Route);
		if (!Root) return false;
		const uint32* KeyCode = nullptr;
		const uint32* CharCode = nullptr;
		FInputKeyManager::Get().GetCodesFromKey(Key, KeyCode, CharCode);
		const FKeyEvent Event(Key, Modifiers(), GameDevice(), false, CharCode ? *CharCode : 0,
			KeyCode ? *KeyCode : 0, User->GetUserIndex());
		for (int32 Index = Route.Widgets.Num() - 1; Index >= 0; --Index)
		{
			const FArrangedWidget& Widget = Route.Widgets[Index];
			if (&Widget.Widget.Get() == Root) break;
			const FReply Reply = bDown ? Widget.Widget->OnKeyDown(Widget.Geometry, Event) : Widget.Widget->OnKeyUp(Widget.Geometry, Event);
			if (Reply.IsEventHandled()) { ApplyUiReply(Reply, Route, *Root, *User); return true; }
		}
		return false;
	}

	void Move(FSceneViewport& Viewport, FVector2D Point, ESurface Surface, float FrameTime, bool bAxis)
	{
		const FVector2D Old = Position;
		Position = Point;
		SetViewportCursor(Viewport);
		if (Surface == ESurface::UI)
		{
			UiPointer(Viewport, Old, EKeys::Invalid, EKind::Move);
		}
		else if (APlayerController* PC = bAxis ? Target.Player.Get() : nullptr)
		{
			const FVector2D Delta = Point - Old;
			const FInputDeviceId Device = GameDevice();
			const uint64 Stamp = FPlatformTime::Cycles64();
			if (Delta.X != 0) PC->InputKey(FInputKeyEventArgs(&Viewport, Device, EKeys::MouseX, Delta.X, FrameTime, 1, Stamp));
			if (Delta.Y != 0 && State == TEXT("running") && Target.Player.IsValid() && Target.Viewport() == &Viewport)
				PC->InputKey(FInputKeyEventArgs(&Viewport, Device, EKeys::MouseY, -Delta.Y, FrameTime, 1, Stamp));
		}
	}

	void SendKey(FSceneViewport& Viewport, const FInputStep& Step)
	{
		const bool bDown = Step.Kind == EKind::Down;
		ESurface Surface = Step.Surface;
		if (bDown)
		{
			if (HeldKeys.Contains(Step.Key)) return;
			HeldKeys.Add(Step.Key, Surface);
			if (Step.Key.IsMouseButton()) MouseButtons.Add(Step.Key);
		}
		else
		{
			const ESurface* HeldSurface = HeldKeys.Find(Step.Key);
			if (!HeldSurface) return;
			Surface = *HeldSurface;
			HeldKeys.Remove(Step.Key);
			MouseButtons.Remove(Step.Key);
		}
		SetViewportCursor(Viewport);
		if (Surface == ESurface::UI)
		{
			bool bHandled;
			if (Step.Key.IsMouseButton())
			{
				UiPointer(Viewport, Position, EKeys::Invalid, EKind::Move);
				bHandled = State == TEXT("running") && UiPointer(Viewport, Position, Step.Key, Step.Kind);
			}
			else
			{
				bHandled = UiKey(Viewport, Step.Key, bDown);
			}
			if (!bHandled) ++UnhandledUi;
		}
		else if (auto* Player = Target.Player.Get())
		{
			Player->InputKey(FInputKeyEventArgs(&Viewport, GameDevice(), Step.Key, bDown ? IE_Pressed : IE_Released,
				bDown ? 1.f : 0.f, false, FPlatformTime::Cycles64()));
		}
	}

	void Release()
	{
		auto* Player = Target.Player.Get();
		FScopedConditionalWorldSwitcher World(Player ? Player->GetWorld() : nullptr);
		if (FSceneViewport* Viewport = Target.Viewport())
		{
			for (const auto& Held : HeldKeys)
			{
				if (Held.Value == ESurface::Game && Target.Player.IsValid())
					Target.Player->InputKey(FInputKeyEventArgs(Viewport, GameDevice(), Held.Key, IE_Released, 0.f,
						false, FPlatformTime::Cycles64()));
			}
		}
		HeldKeys.Reset();
		MouseButtons.Reset();
		if (UiUser && FSlateApplication::IsInitialized())
		{
			if (const auto User = FSlateApplication::Get().GetUser(UiUser->GetUserIndex()))
			{
				User->ReleaseCapture(VirtualPointerIndex);
				const FWidgetPath Previous = Hovered.ToWidgetPath();
				if (const SWidget* Root = UiRoot(Previous))
				{
					const FPointerEvent Leave(User->GetUserIndex(), VirtualPointerIndex, FVector2D::ZeroVector,
						FVector2D::ZeroVector, MouseButtons, EKeys::Invalid, 0.f, Modifiers());
					for (int32 Index = Previous.Widgets.Num() - 1; Index >= 0; --Index)
					{
						const auto& Widget = Previous.Widgets[Index].Widget;
						if (&Widget.Get() == Root) break;
						Widget->OnMouseLeave(Leave);
					}
				}
				User->ClearFocus();
			}
			UiUser.Reset();
		}
	}

	bool Advance(float FrameTime)
	{
		const double Now = FPlatformTime::Seconds();
		if ((Now - StartedAt) * 1000 > MaxRunMs + 5000)
		{
			Failure = TEXT("Input playback exceeded its deadline.");
			return false;
		}
		for (int32 Budget = 64; Budget && Steps.IsValidIndex(Next); --Budget)
		{
			auto* Viewport = Target.Viewport();
			if (!Viewport)
			{
				Failure = TEXT("PIE viewport went away.");
				return false;
			}
			const FGeometry& Geometry = Viewport->GetCachedGeometry();
			const FIntPoint Size = Viewport->GetSizeXY();
			if (Size.X <= 0 || Size.Y <= 0 || Geometry.Scale <= 0 || Geometry.GetLocalSize().IsNearlyZero())
			{
				Failure = TEXT("PIE viewport has no usable geometry.");
				return false;
			}
			FScopedConditionalWorldSwitcher World(Target.Player->GetWorld());
			const FInputStep& Step = Steps[Next];
			if (StepStartedAt == 0)
			{
				StepStartedAt = Now;
				if (Step.Kind == EKind::Move || Step.Kind == EKind::Set)
				{
					MoveFrom = Position;
					MoveTo = Step.bRelative ? Position + Step.Position : Step.Position;
					if (MoveTo.X < 0 || MoveTo.Y < 0 || MoveTo.X >= Size.X || MoveTo.Y >= Size.Y)
					{
						Failure = TEXT("Pointer destination is outside the PIE viewport.");
						return false;
					}
				}
			}
			const double Elapsed = (Now - StepStartedAt) * 1000;
			if (Step.Kind == EKind::Move || Step.Kind == EKind::Set)
				Move(*Viewport, FMath::Lerp(MoveFrom, MoveTo, Step.Ms > 0 ? FMath::Min(1.0, Elapsed / Step.Ms) : 1.0),
					Step.Surface, FrameTime, Step.Kind == EKind::Move);
			else if (Step.Kind != EKind::Wait)
				SendKey(*Viewport, Step);
			else
				SetViewportCursor(*Viewport);
			if (State != TEXT("running")) return false;
			if (Elapsed < Step.Ms) return true;
			if (Step.bLastInAction) ++Completed;
			++Next;
			StepStartedAt = 0;
		}
		return Steps.IsValidIndex(Next);
	}
};

TSharedPtr<FVirtualInputRun> Active;
FTSTicker::FDelegateHandle InputTicker;
FDelegateHandle EndPIE;
TWeakObjectPtr<APlayerController> LastPlayer;
FVector2D LastPosition;
TMap<FString, TSharedRef<FJsonObject>> CompletedRuns;
TArray<FString> ReceiptOrder;

void Finish(const FString& State)
{
	if (!Active) return;
	const auto Run = MoveTemp(Active);
	Run->State = State;
	Run->FinishedAt = FPlatformTime::Seconds();
	LastPlayer = Run->Target.Player;
	LastPosition = Run->Position;
	Run->Release();
	CompletedRuns.Add(Run->Id, Run->Receipt());
	ReceiptOrder.Add(Run->Id);
	if (ReceiptOrder.Num() > 8)
	{
		CompletedRuns.Remove(ReceiptOrder[0]);
		ReceiptOrder.RemoveAt(0);
	}
}

void Cancel()
{
	if (InputTicker.IsValid()) FTSTicker::GetCoreTicker().RemoveTicker(InputTicker);
	InputTicker.Reset();
	Finish(TEXT("cancelled"));
}

TSharedRef<FJsonObject> InputError(const TCHAR* Code, const FString& Message)
{
	return MCPResponse::Fail(MakeShared<FJsonObject>(), Code, Message);
}
}

void MCPPieInput::Shutdown()
{
	Cancel();
	FEditorDelegates::PrePIEEnded.Remove(EndPIE);
	EndPIE.Reset();
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleVirtualInputStatus(const TSharedPtr<FJsonObject>& Params)
{
	FString Id;
	if (Params) Params->TryGetStringField(TEXT("id"), Id);
	if (Active && (Id.IsEmpty() || Active->Id == Id)) return MCPResponse::Ok(Active->Receipt());
	if (Id.IsEmpty() && !ReceiptOrder.IsEmpty()) Id = ReceiptOrder.Last();
	if (const auto* Result = CompletedRuns.Find(Id)) return MCPResponse::Ok(*Result);
	if (!Id.IsEmpty()) return InputError(TEXT("unknown_input_run"), TEXT("No receipt for this input run."));
	const auto Idle = MakeShared<FJsonObject>();
	Idle->SetStringField(TEXT("state"), TEXT("idle"));
	return MCPResponse::Ok(Idle);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleVirtualInput(const TSharedPtr<FJsonObject>& Params)
{
	if (!Params) return InputError(TEXT("input_args_required"), TEXT("Provide an actions array."));
	FString Action;
	Params->TryGetStringField(TEXT("action"), Action);
	if (Action == TEXT("stop"))
	{
		FString Id;
		Params->TryGetStringField(TEXT("id"), Id);
		if (Active && (Id.IsEmpty() || Active->Id == Id)) Cancel();
		return HandleVirtualInputStatus(Params);
	}
	if (!Action.IsEmpty() && Action != TEXT("run")) return InputError(TEXT("invalid_input_action"), Action);
	if (Active) return InputError(TEXT("input_busy"), TEXT("An input scenario is already running."));
	const TArray<TSharedPtr<FJsonValue>>* Actions = nullptr;
	ESurface Surface = ESurface::Game;
	if (!ParseSurface(*Params, Surface) || !Params->TryGetArrayField(TEXT("actions"), Actions)
		|| Actions->IsEmpty() || Actions->Num() > 4096)
		return InputError(TEXT("invalid_input_plan"), TEXT("Provide 1 to 4096 actions and a game or ui target."));
	TSharedPtr<FVirtualInputRun> Run = MakeShared<FVirtualInputRun>();
	Run->ActionCount = Actions->Num();
	for (int32 Index = 0; Index < Actions->Num(); ++Index)
	{
		const TSharedPtr<FJsonObject>* Object = nullptr;
		FString Why = TEXT("Expected an object.");
		if (!(*Actions)[Index]->TryGetObject(Object) || !ParseAction(**Object, Index, Surface, Run->Steps, Why))
			return InputError(TEXT("invalid_input_step"), FString::Printf(TEXT("Action %d. %s"), Index + 1, *Why));
	}
	double TotalMs = 0;
	for (const auto& Step : Run->Steps) TotalMs += Step.Ms;
	if (TotalMs > MaxRunMs) return InputError(TEXT("input_plan_too_long"), TEXT("The input scenario exceeds ten minutes."));
	FString Role;
	Params->TryGetStringField(TEXT("role"), Role);
	const TArray<FTarget> Targets = FindTargets(Role);
	if (Targets.Num() != 1)
		return InputError(TEXT("input_target_required"), Targets.IsEmpty() ? TEXT("Start a local PIE player with a viewport.")
			: TEXT("Several local PIE players are available. Select a role."));
	Run->Target = Targets[0];
	const FIntPoint Size = Run->Target.Viewport()->GetSizeXY();
	Run->Position = LastPlayer == Run->Target.Player ? LastPosition : FVector2D(Size) * 0.5;
	Active = MoveTemp(Run);
	if (!EndPIE.IsValid())
	{
		EndPIE = FEditorDelegates::PrePIEEnded.AddLambda([](bool) { Cancel(); LastPlayer.Reset(); });
	}
	InputTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float FrameTime)
	{
		const auto Run = Active;
		if (Run && Run->Advance(FrameTime)) return true;
		InputTicker.Reset();
		if (Active) Finish(Active->Failure.IsEmpty() ? TEXT("done") : TEXT("failed"));
		return false;
	}));
	return MCPResponse::Ok(Active->Receipt());
}
