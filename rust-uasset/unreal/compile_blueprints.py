"""Run inside Unreal's own Python interpreter in both compile modes."""

import json
import msvcrt
import os
from pathlib import Path
import re
import time
import uuid

import unreal


READY = {"BS_UpToDate", "BS_UpToDateWithWarnings"}
STATUS_TIMEOUT = 4.0
COMPILER_MESSAGE = re.compile(r"LogBlueprint: (Error|Warning): .*?\[Compiler\] (.+)")


def project_file():
    return Path(unreal.Paths.convert_relative_path_to_full(unreal.Paths.get_project_file_path())).resolve()


def read_log(path, offset):
    with path.open("rb") as stream:
        stream.seek(offset)
        return stream.read().decode("utf-8", errors="replace")


def active_log(request):
    if request["log"]:
        files = [Path(request["log"])]
    else:
        folder = Path(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_log_dir()))
        # Log filenames can acquire a suffix when another Unreal process holds the default log open.
        files = list(folder.glob("*.log")) + list(folder.glob("*.txt"))
    offsets = {path: path.stat().st_size for path in files if path.is_file()}
    marker = "RUST_UASSET_LOG_" + uuid.uuid4().hex
    unreal.log(marker)
    deadline = time.monotonic() + STATUS_TIMEOUT
    while time.monotonic() < deadline:
        for path, offset in offsets.items():
            if marker in read_log(path, offset):
                return path
        time.sleep(0.025)
    raise RuntimeError("Could not verify the active Unreal log. Enable file logging; with -ABSLOG use a readable .log file.")


def asset_file(path, mounts, project):
    package, separator, name = path.partition(".")
    pieces = package.split("/")
    if not separator or not name or len(pieces) < 3 or pieces[0] or any(
        not piece or piece in {".", ".."} or "\\" in piece for piece in pieces[1:]
    ):
        raise RuntimeError("Expected a complete Blueprint object path")
    directory = mounts.get(pieces[1])
    if directory is None:
        raise RuntimeError("Asset mount must belong to this project's Content or Plugins directory")
    content = Path(directory).resolve()
    file = content.joinpath(*pieces[2:]).with_suffix(".uasset").resolve()
    if not file.is_relative_to(content) or not file.is_relative_to(project.parent) or not file.is_file():
        raise RuntimeError("Could not find a saved .uasset in the selected project's mount")
    return file


def blueprint_status(blueprint, log, offset):
    path = blueprint.get_path_name()
    name = blueprint.get_name()
    if re.search(r'[\s"=;]', name):
        raise RuntimeError("Asset name cannot be used for a Blueprint status query")
    pattern = re.compile(
        r"(?m)^(?:\[[^\]\r\n]*\]\s*){0,2}\d+\)\s+\S+\s+"
        + re.escape(path) + r"\.Status = (BS_[A-Za-z]+)[ \t]*\r?\n"
    )
    unreal.SystemLibrary.execute_console_command(None, 'GETALL Blueprint Status NAME="' + name + '"')
    deadline = time.monotonic() + STATUS_TIMEOUT
    while time.monotonic() < deadline:
        text = read_log(log, offset)
        matches = pattern.findall(text)
        if len(matches) == 1:
            return matches[0], text
        if matches:
            break
        time.sleep(0.025)
    raise RuntimeError("Unreal did not report a unique post-compile status for " + path)


def diagnostic_lines(log_text, file):
    # Unreal reports the source filename for compiler messages; skip diagnostics of other assets.
    filename = file.name.casefold()
    return [(kind, message) for line in log_text.splitlines()
            if filename in line.casefold()
            for match in [COMPILER_MESSAGE.search(line)] if match
            for kind, message in [match.groups()]]


def load_blueprint(path, request, project, reload=True):
    file = asset_file(path, request["mounts"], project)
    if request["mode"] == "live" and reload:
        loaded = unreal.find_object(None, path)
        if loaded is not None:
            package = loaded.get_outer()
            helpers = unreal.EditorLoadingAndSavingUtils
            if package in helpers.get_dirty_content_packages():
                raise RuntimeError("Package has unsaved editor changes. Save them before compiling its disk version.")
            del loaded
            reloaded, error = helpers.reload_packages(
                [package], interaction_mode=unreal.ReloadPackagesInteractionMode.ASSUME_POSITIVE
            )
            if not reloaded or str(error):
                raise RuntimeError("Could not reload the saved package. " + str(error))

    if request["mode"] == "headless":
        # The commandlet can reach Python before the project's background registry scan.
        registry = unreal.AssetRegistryHelpers.get_asset_registry()
        registry.scan_files_synchronous([file.as_posix()])
    blueprint = unreal.load_object(None, path, follow_redirectors=False)
    if not isinstance(blueprint, unreal.Blueprint):
        raise RuntimeError("Could not load a Blueprint at this path")

    return blueprint, file


def compile_one(path, request, project, log, assets):
    blueprint, file = load_blueprint(path, request, project)
    if time.time() >= request["deadline"]:
        raise RuntimeError("Compile request expired before this Blueprint was compiled")
    diagnostic_offset = log.stat().st_size
    unreal.BlueprintEditorLibrary.compile_blueprint(blueprint)
    status_offset = log.stat().st_size
    status, _ = blueprint_status(blueprint, log, status_offset)
    messages = diagnostic_lines(read_log(log, diagnostic_offset), file)
    outcome = {
        "path": path,
        "success": status in READY,
        "saved": False,
        "status": status,
        "errors": sum(kind == "Error" for kind, _ in messages),
        "warnings": sum(kind == "Warning" for kind, _ in messages),
        "diagnostics": [message for _, message in messages],
    }
    if status not in READY:
        outcome["error"] = "Blueprint compiler returned " + status
    elif request["save"]:
        if time.time() >= request["deadline"]:
            raise RuntimeError("Compile request expired before saving this Blueprint")
        outcome["saved"] = assets.save_loaded_asset(blueprint, only_if_is_dirty=False)
        outcome["success"] = outcome["saved"]
        if not outcome["saved"]:
            outcome["error"] = "Blueprint compiled but its package could not be saved"
    return outcome


def compile_request(request, project):
    if project != Path(request["project"]).resolve():
        raise RuntimeError("Request targets a different Unreal project")
    if request["pid"] is not None and os.getpid() != request["pid"]:
        raise RuntimeError("Request targets a different Unreal Editor process")
    if time.time() >= request["deadline"]:
        raise RuntimeError("Compile request expired before starting")
    if request["mode"] == "live":
        editor = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)
        if editor.get_game_world() is not None:
            raise RuntimeError("Stop Play In Editor before compiling saved packages")

    plugin = getattr(unreal, "K2WorkbenchAssetLibrary", None)
    version = getattr(plugin, "protocol_version", lambda: 0)()
    if request.get("actions") is not None:
        if version < 2:
            raise RuntimeError("Node discovery requires the current K2 Workbench plugin.")
        blueprint, _ = load_blueprint(request["paths"][0], request, project, reload=False)
        action = request["actions"]
        return json.loads(plugin.describe_node_actions(
            blueprint, action["graph"], action["query"], action["pin"], action["limit"]
        ))

    if request.get("patch") is not None:
        if version < 2:
            raise RuntimeError("Update K2 Workbench to a build with safe Blueprint requests.")
        blueprint, _ = load_blueprint(request["paths"][0], request, project)
        return json.loads(plugin.execute_blueprint_patch(
            blueprint, json.dumps(request["patch"], separators=(",", ":"), ensure_ascii=False),
            request.get("revision") or "", request["save"], request["deadline"], request.get("phase_path") or "",
        ))

    log = active_log(request) if version < 2 else None
    assets = unreal.get_editor_subsystem(unreal.EditorAssetSubsystem) if log else None
    result = []
    for path in request["paths"]:
        try:
            if log:
                result.append(compile_one(path, request, project, log, assets))
            else:
                blueprint, _ = load_blueprint(path, request, project)
                reply = json.loads(plugin.compile_blueprint_asset(blueprint, request["save"], request["deadline"]))
                asset = (reply.get("assets") or [{"path": path, "success": False, "saved": False}])[0]
                if "error" in reply:
                    asset["error"] = reply["error"]
                result.append(asset)
        except Exception as error:
            result.append({"path": path, "success": False, "saved": False, "error": str(error)})
    outcome = {"success": all(asset["success"] for asset in result), "assets": result}
    if log:
        outcome["log"] = str(log)
    return outcome


def publish_reply(request, project, result):
    result["project"] = str(project)
    result["mode"] = request["mode"]
    result["request_id"] = request.get("request_id")
    response = Path(request["response"])
    temp = response.with_suffix(".tmp")
    with temp.open("w", encoding="utf-8") as file:
        json.dump(result, file, separators=(",", ":"), ensure_ascii=False)
        file.flush()
        os.fsync(file.fileno())
    temp.replace(response)


def save_progress(phase):
    if not phase or not phase.is_file():
        return {}
    value = phase.read_text(encoding="utf-8").strip()
    return json.loads(value) if value.startswith("{") else {"phase": value}


def main(manifest):
    request = json.loads(Path(manifest).read_text(encoding="utf-8"))
    project = project_file()
    with Path(request["worker_lock"]).open("a+b") as lease:
        lease.seek(0)
        try:
            msvcrt.locking(lease.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError:
            publish_reply(request, project, {"success": False, "phase": "dispatch", "error": "Another uasset operation owns this project's Unreal worker"})
            return
        phase = Path(request["phase_path"]) if request.get("phase_path") else None
        try:
            if phase:
                phase.write_text("apply", encoding="utf-8")
            result = compile_request(request, project)
        except Exception as error:
            progress = save_progress(phase)
            state = "worker" if progress.get("phase") == "save" else "prepare"
            result = {"success": False, "phase": state, "error": str(error)}
            if state == "worker":
                result["save_progress"] = progress
        publish_reply(request, project, result)


main(globals().get("RUST_UASSET_REQUEST") or os.environ["RUST_UASSET_REQUEST"])
