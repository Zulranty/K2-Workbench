"""Call an existing Unreal Editor through the Epic remote_execution module."""

import json
from pathlib import Path
import socket
import sys
import time


def open_port():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def run(engine_path, manifest, worker):
    engine = Path(engine_path)
    sys.path.insert(0, str(engine / "Plugins/Experimental/PythonScriptPlugin/Content/Python"))
    import remote_execution

    request = json.loads(Path(manifest).read_text(encoding="utf-8"))
    project = Path(request["project"]).resolve()
    config = remote_execution.RemoteExecutionConfig()
    config.command_endpoint = ("127.0.0.1", open_port())
    client = remote_execution.RemoteExecution(config)
    client.start()
    try:
        deadline = min(time.time() + 8.0, request["deadline"])
        while time.time() < deadline:
            nodes = [
                node for node in client.remote_nodes
                if node.get("project_name") == project.stem
                and Path(node.get("project_root", "")).resolve() == project.parent
            ]
            if len(nodes) > 1:
                raise RuntimeError("Multiple Unreal Python endpoints match this project")
            if nodes:
                break
            time.sleep(0.2)
        else:
            raise RuntimeError(
                "The open project has no local Python Remote Execution endpoint. "
                "The required settings are on disk; reopen the project to load them."
            )

        client.open_command_connection(nodes[0]["node_id"])
        statement = (
            "import runpy; _rust_uasset_result = runpy.run_path(" + repr(worker)
            + ", init_globals={'RUST_UASSET_REQUEST': " + repr(manifest) + "}); del _rust_uasset_result"
        )
        result = client.run_command(statement, exec_mode=remote_execution.MODE_EXEC_STATEMENT, raise_on_failure=True)
        for entry in result["output"]:
            print(entry["output"], end="")
    finally:
        client.stop()


run(*sys.argv[1:])
