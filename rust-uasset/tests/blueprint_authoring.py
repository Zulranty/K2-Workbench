"""Exercise uasset compile --patch in a disposable Unreal Editor project."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import time


SETUP = """
import unreal
assets = unreal.get_editor_subsystem(unreal.EditorAssetSubsystem)
owner = unreal.BlueprintEditorLibrary.create_blueprint_asset_with_parent("/Game/BP_Owner", unreal.Actor)
assert assets.save_loaded_asset(owner, only_if_is_dirty=False)
caller = unreal.BlueprintEditorLibrary.create_blueprint_asset_with_parent(
    "/Game/BP_Caller", unreal.load_class(None, "/Game/BP_Owner.BP_Owner_C")
)
assert assets.save_loaded_asset(caller, only_if_is_dirty=False)
"""


def run(args, expect_success=True):
    result = subprocess.run(args, capture_output=True, encoding="utf-8", errors="replace", timeout=240)
    if (result.returncode == 0) != expect_success:
        raise AssertionError(f"{args[0]} returned {result.returncode}\n{result.stdout}\n{result.stderr}")
    return result.stdout.strip()


def sha(path):
    return hashlib.sha256(path.read_bytes()).digest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--uasset", type=Path, required=True)
    parser.add_argument("--editor-cmd", type=Path, required=True)
    parser.add_argument("--plugin-package", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, help="Keep the fixture in a new directory")
    parser.add_argument("--live", action="store_true", help="Also test with a separate running editor")
    args = parser.parse_args()
    temporary = None
    if args.work_dir:
        root = args.work_dir.resolve()
        root.mkdir()
    else:
        temporary = tempfile.TemporaryDirectory(prefix="rust-uasset-smoke-")
        root = Path(temporary.name)

    editor = args.editor_cmd.resolve()
    uasset = args.uasset.resolve()
    project = root / "Authoring.uproject"
    project.write_text(json.dumps({
        "FileVersion": 3,
        "Plugins": [
            {"Name": "K2Workbench", "Enabled": True},
            {"Name": "PythonScriptPlugin", "Enabled": True},
            {"Name": "UnrealMCPBridge", "Enabled": False},
        ],
    }), encoding="utf-8")
    shutil.copytree(args.plugin_package, root / "Plugins" / "K2Workbench")
    bootstrap = root / "bootstrap.py"
    bootstrap.write_text(SETUP, encoding="utf-8")
    run([str(editor), str(project), "-run=pythonscript", f"-script={bootstrap}",
         "-unattended", "-nullrhi", "-NoSound", "-NoSplash", "-NoCrashReporter", "-stdout"])
    owner, caller = (root / "Content" / (name + ".uasset") for name in ("BP_Owner", "BP_Caller"))
    patch_file = root / "patch.json"

    def patch(target, graph, operations, *, success=True, save=True, mode="headless"):
        patch_file.write_text(json.dumps([[graph, operations]]), encoding="utf-8")
        command = [str(uasset), "compile", "--project", str(project), "--editor-cmd", str(editor),
                   "--patch", str(patch_file), "/Game/" + target]
        if not save:
            command.append("--no-save")
        result = json.loads(run(command, success))
        if not save:
            assert result["mode"] == mode and result["success"] == success, result
            if mode == "live":
                assert result["transport"] == "native", result
        elif success:
            assert result == {"ok": True}, result
        else:
            assert result.get("ok") is False and result.get("error"), result
        return result

    def snapshot(asset, graph):
        return json.loads(run([str(uasset), str(asset), graph, "--snapshot"]))["nodes"]

    patch("BP_Owner", "RegisteredSequence", [
        ["fn"], ["node", "seq", "/Script/BlueprintGraph.K2Node_ExecutionSequence"],
        ["+", "entry.then", "seq.execute"],
    ])
    nodes = snapshot(owner, "RegisteredSequence")
    entry = nodes["K2Node_FunctionEntry_0"]
    (spawned,) = [data for name, data in nodes.items() if name.startswith("K2Node_ExecutionSequence")]
    source = next(row for row in entry[1] if row[0].endswith(".then"))
    execute = next(row for row in spawned[0] if row[0].endswith(".execute"))
    assert source[-1] == [execute[0].split(".", 1)[0]], nodes

    command = [str(uasset), "compile", "--project", str(project), "--editor-cmd", str(editor),
               "--patch", "-", "/Game/BP_Owner"]

    def apply_queue(graph):
        queued = [
            [[graph, [["fn"], ["branch", "gate"]]]],
            [[graph, [["+", "entry.then", "gate.execute"]]]],
            [[graph + "Other", [["fn"], ["branch", "other"]]]],
        ]
        output = subprocess.run(command, input="\n".join(map(json.dumps, queued)),
                                capture_output=True, encoding="utf-8", timeout=240)
        assert output.returncode == 0 and not output.stderr, (output.stdout, output.stderr)
        assert output.stdout.strip() == '{"ok":true}', output.stdout
        nodes = snapshot(owner, graph)
        entry = nodes["K2Node_FunctionEntry_0"]
        (gate,) = [data for name, data in nodes.items() if name.startswith("K2Node_IfThenElse")]
        execute = next(pin for pin in gate[0] if pin[0].endswith(".execute"))
        then = next(pin for pin in entry[1] if pin[0].endswith(".then"))
        assert then[-1] == [execute[0].split(".", 1)[0]], nodes
        assert any(name.startswith("K2Node_IfThenElse") for name in snapshot(owner, graph + "Other"))

    apply_queue("QueuedFunction")

    patch("BP_Owner", "CheckLimit", [
        ["fn"], ["in", "Value", "int"], ["out", "Over", "bool"],
        ["call", "compare", "/Script/Engine.KismetMathLibrary:Greater_IntInt"],
        ["+", "entry.Value", "compare.A"], ["=", "compare.B", "10"],
        ["+", "compare.ReturnValue", "return.Over"],
    ])
    nodes = snapshot(owner, "CheckLimit")
    compare_in, compare_out = nodes["K2Node_CallFunction_0"]
    value = next(row for row in nodes["K2Node_FunctionEntry_0"][1] if row[0].endswith(".Value"))
    over = next(row for row in nodes["K2Node_FunctionResult_0"][0] if row[0].endswith(".Over"))
    assert [row[0].split(".")[1] for row in compare_in] == ["A", "B"], nodes
    assert compare_in[1][-1] == "10", nodes
    assert value[-1] == [compare_in[0][0].split(".")[0]], nodes
    assert compare_out[0][-1] == [over[0].split(".")[0]], nodes

    patch("BP_Caller", "Invoke", [
        ["fn"], ["in", "MyValue", "int"], ["call", "check", "self:CheckLimit"],
        ["+", "entry.then", "check.execute"], ["+", "entry.MyValue", "check.Value"],
    ])
    old = sha(owner), sha(caller)
    failed = patch("BP_Owner", "CheckLimit", [["remove-in", "Value"]], success=False)
    assert "Disconnect" in failed["error"] and old == (sha(owner), sha(caller)), failed

    patch("BP_Owner", "CheckLimit", [
        ["rename-in", "Value", "NewValue"], ["in", "Enabled", "bool", "true"],
    ])
    nodes = snapshot(caller, "Invoke")
    call_inputs = nodes["K2Node_CallFunction_0"][0]
    new_value = next(row for row in call_inputs if row[0].endswith(".NewValue"))
    enabled = next(row for row in call_inputs if row[0].endswith(".Enabled"))
    source = next(row for row in nodes["K2Node_FunctionEntry_0"][1] if row[0].endswith(".MyValue"))
    assert source[-1] == [new_value[0].split(".")[0]], nodes
    assert enabled[-1] == "true", nodes
    assert old[0] != sha(owner) and old[1] != sha(caller)

    old = sha(owner)
    result = patch("BP_Owner", "Scratch", [["fn"], ["branch", "br"]], save=False)
    assert not result["assets"][0]["saved"] and old == sha(owner), result

    fragment = root / "branch.txt"
    fragment.write_text(
        'Begin Object Class=/Script/BlueprintGraph.K2Node_IfThenElse Name="K2Node_IfThenElse_91"\n'
        '   NodePosX=400\n'
        '   NodeGuid=01618E284BCC47C6A30320CA167BB08B\n'
        '   CustomProperties Pin (PinId=20618E284BCC47C6A30320CA167BB08B,PinName="execute",PinType.PinCategory="exec",)\n'
        '   CustomProperties Pin (PinId=30618E284BCC47C6A30320CA167BB08B,PinName="then",Direction="EGPD_Output",PinType.PinCategory="exec",)\n'
        '   CustomProperties Pin (PinId=40618E284BCC47C6A30320CA167BB08B,PinName="else",Direction="EGPD_Output",PinType.PinCategory="exec",)\n'
        '   CustomProperties Pin (PinId=50618E284BCC47C6A30320CA167BB08B,PinName="Condition",PinType.PinCategory="bool",DefaultValue="true",)\n'
        'End Object\n', encoding="utf-8")
    patch("BP_Owner", "PasteExample", [["fn"], ["paste-file", fragment.name]])
    assert any(name.startswith("K2Node_IfThenElse") for name in snapshot(owner, "PasteExample"))

    def connect_pasted_gate(mode):
        before = sha(owner)
        rejected = patch("BP_Owner", "CheckLimit", [
            ["paste-file", fragment.name, {"gate": "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF"}],
        ], success=False, mode=mode)
        assert "No imported node has NodeGuid" in rejected["error"] and before == sha(owner), rejected
        if mode == "live":
            wrong_pin = patch("BP_Owner", "CheckLimit", [
                ["-", "entry.then", "return.execute"],
                ["paste-file", fragment.name, "gate"],
                ["+", "entry.then", "gate.MissingPin"],
            ], success=False, mode=mode)
            assert "gate.MissingPin" in wrong_pin["error"] and before == sha(owner), wrong_pin

        patch("BP_Owner", "CheckLimit", [
            ["-", "entry.then", "return.execute"],
            ["paste-file", fragment.name, "gate"],
            ["+", "entry.then", "gate.execute"], ["+", "gate.then", "return.execute"],
        ], mode=mode)
        saved = snapshot(owner, "CheckLimit")
        (branch,) = [data for name, data in saved.items() if name.startswith("K2Node_IfThenElse")]
        entry = saved["K2Node_FunctionEntry_0"]
        result = saved["K2Node_FunctionResult_0"]
        assert pin(entry[1], "then")[-1] == [pin_id(pin(branch[0], "execute"))], saved
        assert pin(branch[1], "then")[-1] == [pin_id(pin(result[0], "execute"))], saved

    def pin(rows, name):
        return next(row for row in rows if row[0].endswith("." + name))

    def pin_id(row):
        return row[0].split(".", 1)[0]

    def connect_multiple_pasted_gates():
        original = fragment.read_text(encoding="utf-8")
        original = original.replace("K2Node_IfThenElse_91", "K2Node_IfThenElse_93")
        second = original.replace("K2Node_IfThenElse_93", "K2Node_IfThenElse_94")
        second = second.replace("618E284BCC47C6A30320CA167BB08B", "718E284BCC47C6A30320CA167BB08B")
        pair = root / "pair.txt"
        pair.write_text(original + second, encoding="utf-8")
        patch("BP_Owner", "PasteExample", [
            ["paste-file", pair.name, {
                "a": "01618E284BCC47C6A30320CA167BB08B", "b": "01718E284BCC47C6A30320CA167BB08B",
            }],
            ["+", "entry.then", "a.execute"], ["+", "a.then", "b.execute"],
        ])
        saved = snapshot(owner, "PasteExample")
        branches = [data for name, data in saved.items() if name.startswith("K2Node_IfThenElse")]
        assert len(branches) == 3, saved
        source = pin(saved["K2Node_FunctionEntry_0"][1], "then")[-1]
        a = next(branch for branch in branches if any(pin_id(row) in source for row in branch[0]))
        b = next(branch for branch in branches if any(
            pin_id(row) in pin(a[1], "then")[-1] for row in branch[0]
        ))
        assert a == saved["K2Node_IfThenElse_93"], saved
        assert b == saved["K2Node_IfThenElse_94"], saved

    connect_multiple_pasted_gates()
    if not args.live:
        connect_pasted_gate("headless")

    old = sha(owner)
    result = patch("BP_Owner", "Rejected", [["fn"], ["branch", "test"], ["+", "missing.pin", "test.execute"]], success=False)
    assert "Pin not found" in result["error"] and old == sha(owner), result
    print("Blueprint authoring smoke passed: create, native call, caller migration, paste, paste wiring, no-save, rejection")

    if args.live:
        live_log = root / "live.log"
        startup = subprocess.STARTUPINFO()
        startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        startup.wShowWindow = subprocess.SW_HIDE
        flags = ["-unattended", "-nullrhi", "-NoSound", "-NoSplash", "-NoCrashReporter",
                 "-DisablePlugins=PythonScriptPlugin",
                 "-NoRestoreOpenAssetTabs", f"-abslog={live_log}"]
        child = subprocess.Popen([str(editor.with_name("UnrealEditor.exe")), str(project), *flags],
                                 startupinfo=startup, creationflags=subprocess.CREATE_NO_WINDOW,
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            deadline = time.monotonic() + 120
            while time.monotonic() < deadline and child.poll() is None:
                if (list((root / "Saved/K2WorkbenchAsset/live").glob("*.json")) and live_log.is_file()
                        and "LogInit: Display: Engine is initialized." in live_log.read_text(errors="replace")):
                    break
                time.sleep(1)
            else:
                raise RuntimeError(f"Test editor did not start. Log: {live_log}")

            apply_queue("LiveQueue")
            old = sha(owner)
            failed = patch("BP_Owner", "LiveRejected", [
                ["fn"], ["branch", "br"], ["+", "missing.pin", "br.execute"],
            ], success=False, mode="live")
            assert "Pin not found" in failed["error"] and "could not restore" not in failed["error"], failed
            assert old == sha(owner), failed
            result = patch("BP_Owner", "LiveRejected", [["fn"], ["branch", "br"]], save=False, mode="live")
            assert not result["assets"][0]["saved"] and old == sha(owner), result
            connect_pasted_gate("live")
            print("Live editor authoring smoke passed: save, rollback, no-save, and paste wiring")
        finally:
            child.terminate()
            child.wait(timeout=20)
    if temporary:
        temporary.cleanup()


if __name__ == "__main__":
    main()
