#include "RustUAssetLiveEditor.h"

#if PLATFORM_WINDOWS

#include "K2WorkbenchAssetLibrary.h"
#include "Containers/Ticker.h"
#include "Dom/JsonObject.h"
#include "Editor.h"
#include "Engine/Blueprint.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "IO/IoHash.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "PackageTools.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/PackageFileSummary.h"
#include "UObject/UObjectGlobals.h"
#include "Windows/WindowsHWrapper.h"

DEFINE_LOG_CATEGORY_STATIC(LogRustUAssetLiveEditor, Log, All);

namespace
{
constexpr int32 Protocol = 1;
constexpr int32 MaxSessionLength = 96;

FString WriteJson(const TSharedRef<FJsonObject>& Object)
{
	FString Text;
	FJsonSerializer::Serialize(Object, TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text));
	return Text;
}

TSharedPtr<FJsonObject> ReadJson(const FString& Text)
{
	TSharedPtr<FJsonObject> Object;
	FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Object);
	return Object;
}

bool Publish(const FString& File, const FString& Text)
{
	const FString Temp = File + TEXT(".tmp");
	return FFileHelper::SaveStringToFile(Text, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)
		&& IFileManager::Get().Move(*File, *Temp, true, false, false, true);
}

FString String(const FJsonObject& Object, const TCHAR* Key)
{
	FString Value;
	Object.TryGetStringField(Key, Value);
	return Value;
}

TSharedRef<FJsonObject> MakeLiveErrorReply(const FString& Message, const TCHAR* Phase = TEXT("prepare"))
{
	const auto Result = MakeShared<FJsonObject>();
	Result->SetBoolField(TEXT("success"), false);
	Result->SetStringField(TEXT("error"), Message);
	Result->SetStringField(TEXT("phase"), Phase);
	return Result;
}

bool HasTime(double Deadline)
{
	const auto Now = FDateTime::UtcNow();
	return Now.ToUnixTimestamp() + Now.GetMillisecond() / 1000.0 < Deadline;
}

bool IsSession(const FString& Name)
{
	const int32 PrefixLength = Name.StartsWith(TEXT("request-")) || Name.StartsWith(TEXT("compile-")) ? 8 : 0;
	if (!PrefixLength || Name.Len() <= PrefixLength || Name.Len() > MaxSessionLength)
	{
		return false;
	}
	for (const TCHAR Char : Name)
	{
		if (!((Char >= 'a' && Char <= 'z') || (Char >= 'A' && Char <= 'Z')
			|| (Char >= '0' && Char <= '9') || Char == '-' || Char == '_'))
		{
			return false;
		}
	}
	return true;
}

bool MatchesLoadedPackage(const UPackage& Package, const FString& File)
{
	const FIoHash LoadedHash = Package.GetSavedHash();
	if (LoadedHash.IsZero())
	{
		return false;
	}
	for (const TCHAR* Extension : {TEXT("uexp"), TEXT("ubulk"), TEXT("uptnl"), TEXT("upayload")})
	{
		if (FPaths::FileExists(FPaths::ChangeExtension(File, Extension)))
		{
			return false;
		}
	}
	TUniquePtr<FArchive> Reader(IFileManager::Get().CreateFileReader(*File));
	if (!Reader)
	{
		return false;
	}
	FPackageFileSummary Summary;
	*Reader << Summary;
	if (Reader->IsError() || Summary.GetSavedHash() != LoadedHash)
	{
		return false;
	}

	// Match SavePackage's hash of the header and exports, with the hash field zeroed.
	// Recomputing it also detects outside writes that did not update the stored hash.
	const int64 Offset = Summary.GetSavedHashRelativeOffset();
	const int64 End = Summary.PayloadTocOffset > 0 ? Summary.PayloadTocOffset : Reader->TotalSize();
	const FIoHash::ByteArray Zero{};
	if (Offset < 0 || End > Reader->TotalSize() || Offset + static_cast<int64>(sizeof(Zero)) > End)
	{
		return false;
	}
	FIoHashBuilder Hash;
	TArray<uint8> Buffer;
	Buffer.SetNumUninitialized(static_cast<int32>(FMath::Min<int64>(End, 64 * 1024)));
	const auto ReadRange = [&](int64 Start, int64 Limit)
	{
		Reader->Seek(Start);
		while (!Reader->IsError() && Start < Limit)
		{
			const int64 Count = FMath::Min<int64>(Limit - Start, Buffer.Num());
			Reader->Serialize(Buffer.GetData(), Count);
			Hash.Update(Buffer.GetData(), Count);
			Start += Count;
		}
	};
	ReadRange(0, Offset);
	Hash.Update(Zero, sizeof(Zero));
	ReadRange(Offset + sizeof(Zero), End);
	return !Reader->IsError() && Hash.Finalize() == LoadedHash;
}

UBlueprint* LoadBlueprint(const FString& Path, bool bReload, FString& Message)
{
	FString File;
	if (!FPackageName::IsValidObjectPath(Path)
		|| !FPackageName::TryConvertLongPackageNameToFilename(FPackageName::ObjectPathToPackageName(Path),
			File, FPackageName::GetAssetPackageExtension()))
	{
		Message = TEXT("Expected a complete Blueprint object path in a project mount");
		return nullptr;
	}
	File = FPaths::ConvertRelativePathToFull(File);
	const FString Content = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir());
	const FString Plugins = FPaths::ConvertRelativePathToFull(FPaths::ProjectPluginsDir());
	if ((!FPaths::IsUnderDirectory(File, Content) && !FPaths::IsUnderDirectory(File, Plugins)) || !FPaths::FileExists(File))
	{
		Message = TEXT("Could not find a saved Blueprint in the project's Content or Plugins directory: ") + Path;
		return nullptr;
	}
	if (bReload)
	{
		if (auto* Loaded = FindObject<UBlueprint>(nullptr, *Path))
		{
			auto* Package = Loaded->GetOutermost();
			if (Package->IsDirty())
			{
				Message = TEXT("Package has unsaved editor changes. Save them before compiling its disk version.");
				return nullptr;
			}
			if (MatchesLoadedPackage(*Package, File))
			{
				return Loaded;
			}
			FText ReloadError;
			if (!UPackageTools::ReloadPackages({Package}, ReloadError, EReloadPackagesInteractionMode::AssumePositive)
				|| !ReloadError.IsEmpty())
			{
				Message = TEXT("Could not reload the saved package. ") + ReloadError.ToString();
				return nullptr;
			}
		}
	}
	auto* Blueprint = Cast<UBlueprint>(StaticLoadObject(UBlueprint::StaticClass(), nullptr, *Path, nullptr, LOAD_NoRedirects));
	if (!Blueprint)
	{
		Message = TEXT("Could not load a Blueprint at this path: ") + Path;
	}
	return Blueprint;
}

TSharedRef<FJsonObject> Execute(const FJsonObject& Request, const FString& Session, const FString& Directory, const FString& Project)
{
	if (!FPaths::IsSamePath(String(Request, TEXT("project")), Project))
	{
		return MakeLiveErrorReply(TEXT("Request targets a different Unreal project"));
	}
	uint32 Pid = 0;
	if (!Request.TryGetNumberField(TEXT("pid"), Pid) || Pid != FPlatformProcess::GetCurrentProcessId())
	{
		return MakeLiveErrorReply(TEXT("Request targets a different Unreal Editor process"));
	}
	double Deadline = 0;
	if (!Request.TryGetNumberField(TEXT("deadline"), Deadline) || !HasTime(Deadline))
	{
		return MakeLiveErrorReply(TEXT("Request expired before starting"));
	}
	if (!GEditor || GEditor->PlayWorld)
	{
		return MakeLiveErrorReply(TEXT("Stop Play In Editor before compiling saved packages"));
	}
	const TArray<TSharedPtr<FJsonValue>>* Paths = nullptr;
	bool bSave = false;
	if (!Request.TryGetArrayField(TEXT("paths"), Paths) || Paths->IsEmpty() || !Request.TryGetBoolField(TEXT("save"), bSave))
	{
		return MakeLiveErrorReply(TEXT("Invalid Blueprint target list or save option"));
	}
	const TSharedPtr<FJsonObject>* Actions = nullptr;
	const bool bActions = Request.TryGetObjectField(TEXT("actions"), Actions);
	const TArray<TSharedPtr<FJsonValue>>* Patch = nullptr;
	const bool bPatch = Request.TryGetArrayField(TEXT("patch"), Patch);
	const FString Id = String(Request, TEXT("request_id"));
	if (((bActions || bPatch) && Paths->Num() != 1) || (bActions && bPatch) || (bPatch && bSave && Id.IsEmpty())
		|| (!Id.IsEmpty() && (!bPatch || !bSave || Session != TEXT("request-") + Id)))
	{
		return MakeLiveErrorReply(TEXT("Invalid Blueprint request and session combination"));
	}
	if (bActions || bPatch)
	{
		FString Message;
		auto* Blueprint = LoadBlueprint((*Paths)[0]->AsString(), !bActions, Message);
		if (!Blueprint)
		{
			return MakeLiveErrorReply(Message);
		}
		FString Result;
		if (bActions)
		{
			int32 Limit = 6;
			(*Actions)->TryGetNumberField(TEXT("limit"), Limit);
			Result = UK2WorkbenchAssetLibrary::DescribeNodeActions(Blueprint, String(**Actions, TEXT("graph")),
				String(**Actions, TEXT("query")), String(**Actions, TEXT("pin")), Limit);
		}
		else
		{
			FString PatchText;
			FJsonSerializer::Serialize(*Patch, TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&PatchText));
			if (!Id.IsEmpty() && !Publish(Directory / TEXT("phase"), TEXT("apply")))
			{
				return MakeLiveErrorReply(TEXT("Could not record the patch phase"));
			}
			Result = UK2WorkbenchAssetLibrary::ExecuteBlueprintPatch(Blueprint, PatchText, String(Request, TEXT("revision")),
				bSave, Deadline, Id.IsEmpty() ? FString() : Directory / TEXT("phase"));
		}
		const auto Parsed = ReadJson(Result);
		return Parsed ? Parsed.ToSharedRef() : MakeLiveErrorReply(TEXT("Unreal returned an invalid Blueprint operation result"), TEXT("worker"));
	}

	TArray<TSharedPtr<FJsonValue>> Assets;
	bool bSuccess = true;
	for (const auto& Entry : *Paths)
	{
		FString Message;
		const FString Path = Entry->AsString();
		TSharedPtr<FJsonObject> Row;
		if (HasTime(Deadline))
		{
			if (auto* Blueprint = LoadBlueprint(Path, true, Message))
			{
				const auto Reply = ReadJson(UK2WorkbenchAssetLibrary::CompileBlueprintAsset(Blueprint, bSave, Deadline));
				const TArray<TSharedPtr<FJsonValue>>* Compiled = nullptr;
				if (Reply && Reply->TryGetArrayField(TEXT("assets"), Compiled) && !Compiled->IsEmpty())
				{
					Row = (*Compiled)[0]->AsObject();
				}
				Message = Reply ? String(*Reply, TEXT("error")) : TEXT("Unreal returned an invalid compile result");
			}
		}
		else
		{
			Message = TEXT("Compile request expired before this Blueprint was compiled");
		}
		if (!Row)
		{
			Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("path"), Path);
			Row->SetBoolField(TEXT("success"), false);
			Row->SetBoolField(TEXT("saved"), false);
		}
		if (!Message.IsEmpty())
		{
			Row->SetStringField(TEXT("error"), Message);
		}
		bSuccess &= Row->GetBoolField(TEXT("success"));
		Assets.Add(MakeShared<FJsonValueObject>(Row));
	}
	const auto Reply = MakeShared<FJsonObject>();
	Reply->SetBoolField(TEXT("success"), bSuccess);
	Reply->SetArrayField(TEXT("assets"), MoveTemp(Assets));
	return Reply;
}

struct FHandle
{
	explicit FHandle(HANDLE In = INVALID_HANDLE_VALUE) : Value(In) {}
	~FHandle() { if (IsValid()) { ::CloseHandle(Value); } }
	FHandle(const FHandle&) = delete;
	FHandle& operator=(const FHandle&) = delete;
	bool IsValid() const { return Value && Value != INVALID_HANDLE_VALUE; }
	HANDLE Value;
};

HANDLE CreateLocalPipe(const FString& Name)
{
	HANDLE RawToken = nullptr;
	if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &RawToken))
	{
		return INVALID_HANDLE_VALUE;
	}
	const FHandle Token(RawToken);
	DWORD Bytes = 0;
	::GetTokenInformation(Token.Value, TokenUser, nullptr, 0, &Bytes);
	if (!Bytes)
	{
		return INVALID_HANDLE_VALUE;
	}
	TArray<uint8> TokenData;
	TokenData.SetNumUninitialized(Bytes);
	if (!::GetTokenInformation(Token.Value, TokenUser, TokenData.GetData(), Bytes, &Bytes))
	{
		return INVALID_HANDLE_VALUE;
	}
	auto* Sid = reinterpret_cast<const TOKEN_USER*>(TokenData.GetData())->User.Sid;
	TArray<uint8> AclData;
	AclData.SetNumUninitialized(sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + ::GetLengthSid(Sid));
	auto* Acl = reinterpret_cast<PACL>(AclData.GetData());
	SECURITY_DESCRIPTOR Descriptor;
	if (!::InitializeAcl(Acl, AclData.Num(), ACL_REVISION)
		|| !::AddAccessAllowedAce(Acl, ACL_REVISION, GENERIC_ALL, Sid)
		|| !::InitializeSecurityDescriptor(&Descriptor, SECURITY_DESCRIPTOR_REVISION)
		|| !::SetSecurityDescriptorDacl(&Descriptor, true, Acl, false))
	{
		return INVALID_HANDLE_VALUE;
	}
	SECURITY_ATTRIBUTES Security{ sizeof(SECURITY_ATTRIBUTES), &Descriptor, false };
	return ::CreateNamedPipeW(*Name, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
		PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 4096, 0, &Security);
}
}

struct FRustUAssetLiveEditor::FState
{
	enum class EOperation { Connect, Read };

	const FString Project = FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
	const FString Base = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("K2WorkbenchAsset"));
	const FString Endpoint = Base / TEXT("live") / (LexToString(FPlatformProcess::GetCurrentProcessId()) + TEXT(".json"));
	const FString Name = FString::Printf(TEXT("\\\\.\\pipe\\k2-workbench-asset-%u-%s"), FPlatformProcess::GetCurrentProcessId(), *FGuid::NewGuid().ToString());
	FHandle Event{::CreateEventW(nullptr, true, false, nullptr)};
	FHandle Pipe{CreateLocalPipe(Name)};
	OVERLAPPED Io{};
	FTSTicker::FDelegateHandle Ticker;
	EOperation Operation = EOperation::Connect;
	bool bPending = false;
	bool bPublished = false;
	DWORD Bytes = 0;
	double ReadDeadline = 0;
	uint8 Message[MaxSessionLength]{};

	~FState()
	{
		if (Ticker.IsValid())
		{
			FTSTicker::GetCoreTicker().RemoveTicker(Ticker);
		}
		if (bPublished)
		{
			IFileManager::Get().Delete(*Endpoint);
		}
		CancelIo();
	}

	bool Register()
	{
		if (!Pipe.IsValid() || !Event.IsValid() || !IFileManager::Get().MakeDirectory(*FPaths::GetPath(Endpoint), true)
			|| !Listen())
		{
			return false;
		}
		const auto Details = MakeShared<FJsonObject>();
		Details->SetNumberField(TEXT("protocol"), Protocol);
		Details->SetNumberField(TEXT("pid"), FPlatformProcess::GetCurrentProcessId());
		Details->SetStringField(TEXT("project"), Project);
		Details->SetStringField(TEXT("pipe"), Name);
		bPublished = Publish(Endpoint, WriteJson(Details));
		if (bPublished)
		{
			Ticker = FTSTicker::GetCoreTicker().AddTicker(TEXT("RustUAssetLiveEditor"), 0.0f,
				[this](float) { return Tick(); });
		}
		return bPublished;
	}

	void CancelIo()
	{
		if (bPending)
		{
			::CancelIoEx(Pipe.Value, &Io);
			DWORD Ignored = 0;
			::GetOverlappedResult(Pipe.Value, &Io, &Ignored, true);
			bPending = false;
		}
	}

	void Prepare(EOperation Next)
	{
		Operation = Next;
		::ResetEvent(Event.Value);
		Io = {};
		Io.hEvent = Event.Value;
		Bytes = 0;
	}

	bool Listen()
	{
		Prepare(EOperation::Connect);
		if (::ConnectNamedPipe(Pipe.Value, &Io))
		{
			return true;
		}
		const DWORD Code = ::GetLastError();
		bPending = Code == ERROR_IO_PENDING;
		return bPending || Code == ERROR_PIPE_CONNECTED;
	}

	bool Restart()
	{
		CancelIo();
		::DisconnectNamedPipe(Pipe.Value);
		if (Listen())
		{
			return true;
		}
		IFileManager::Get().Delete(*Endpoint);
		bPublished = false;
		UE_LOG(LogRustUAssetLiveEditor, Warning, TEXT("Could not restart the live editor pipe for %s"), *Project);
		return false;
	}

	bool Tick()
	{
		if (IsEngineExitRequested())
		{
			return false;
		}
		for (int32 Step = 0; Step < 2; ++Step)
		{
			if (bPending && !::GetOverlappedResult(Pipe.Value, &Io, &Bytes, false))
			{
				if (::GetLastError() == ERROR_IO_INCOMPLETE)
				{
					if (Operation == EOperation::Read && FPlatformTime::Seconds() >= ReadDeadline)
					{
						return Restart();
					}
					return true;
				}
				bPending = false;
				return Restart();
			}
			bPending = false;
			if (Operation == EOperation::Read)
			{
				if (Bytes)
				{
					const FUTF8ToTCHAR Session(reinterpret_cast<const UTF8CHAR*>(Message), Bytes);
					Handle(FString(Session.Length(), Session.Get()));
				}
				return Restart();
			}
			Prepare(EOperation::Read);
			ReadDeadline = FPlatformTime::Seconds() + 2.0;
			if (!::ReadFile(Pipe.Value, Message, sizeof(Message), &Bytes, &Io))
			{
				bPending = ::GetLastError() == ERROR_IO_PENDING;
				if (!bPending)
				{
					return Restart();
				}
			}
		}
		return true;
	}

	void Handle(const FString& Session)
	{
		if (!IsSession(Session))
		{
			return;
		}
		const FString Directory = Session.StartsWith(TEXT("request-")) ? Base / TEXT("requests") / Session : Base / Session;
		const FString Response = Directory / TEXT("response.json");
		FString Text;
		if (FPaths::FileExists(Response) || !FFileHelper::LoadFileToString(Text, *(Directory / TEXT("request.json"))))
		{
			return;
		}
		const auto Request = ReadJson(Text);
		const FHandle Worker(::CreateFileW(*(Base / TEXT("worker.lock")), GENERIC_READ | GENERIC_WRITE,
			FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
		OVERLAPPED Lock{};
		TSharedRef<FJsonObject> Result = MakeLiveErrorReply(TEXT("Invalid live editor request"));
		if (Request)
		{
			if (Worker.IsValid() && ::LockFileEx(Worker.Value, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &Lock))
			{
				Result = Execute(*Request, Session, Directory, Project);
			}
			else
			{
				Result = MakeLiveErrorReply(TEXT("Another uasset operation owns this project's Unreal worker"), TEXT("dispatch"));
			}
			Result->SetStringField(TEXT("request_id"), String(*Request, TEXT("request_id")));
		}
		Result->SetStringField(TEXT("project"), Project);
		Result->SetStringField(TEXT("mode"), TEXT("live"));
		Result->SetStringField(TEXT("transport"), TEXT("native"));
		if (!Publish(Response, WriteJson(Result)))
		{
			UE_LOG(LogRustUAssetLiveEditor, Warning, TEXT("Could not publish response for %s"), *Session);
		}
	}
};

#else
struct FRustUAssetLiveEditor::FState {};
#endif

FRustUAssetLiveEditor::FRustUAssetLiveEditor() = default;
FRustUAssetLiveEditor::~FRustUAssetLiveEditor() = default;

void FRustUAssetLiveEditor::Start()
{
#if PLATFORM_WINDOWS
	if (!State && !FPaths::GetProjectFilePath().IsEmpty())
	{
		State = MakeUnique<FState>();
		if (!State->Register())
		{
			UE_LOG(LogRustUAssetLiveEditor, Warning, TEXT("Could not start the RustUAssetEditor live pipe"));
			State.Reset();
		}
	}
#endif
}

void FRustUAssetLiveEditor::Stop()
{
	State.Reset();
}
