use std::fs;
use std::io::Write;
use std::path::Path;
use std::process::{Command, Output, Stdio};

const WIDGET: &[u8] = include_bytes!("data/WBP_AnimTest.uasset");
const TABLE: &[u8] = include_bytes!("data/DT_MyTable1.uasset");

fn cli(root: &Path) -> Command {
    let mut command = Command::new(env!("CARGO_BIN_EXE_uasset"));
    command.current_dir(root);
    command
}

fn ok(output: Output) -> String {
    assert!(
        output.status.success(),
        "stdout: {}\nstderr: {}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    String::from_utf8(output.stdout).unwrap()
}

fn git(root: &Path, args: &[&str]) {
    ok(Command::new("git")
        .current_dir(root)
        .args(args)
        .output()
        .unwrap());
}

fn place(root: &Path, path: &str, data: &[u8]) {
    let path = root.join(path);
    fs::create_dir_all(path.parent().unwrap()).unwrap();
    fs::write(path, data).unwrap();
}

#[test]
fn stateless_read_returns_a_revision_without_creating_a_cache() {
    let directory = tempfile::tempdir().unwrap();
    let root = directory.path();
    place(root, "Fixture.uproject", b"{}");
    place(root, "Content/WBP_AnimTest.uasset", WIDGET);
    let output = ok(cli(root)
        .args([
            "Content/WBP_AnimTest.uasset",
            "EventGraph",
            "--snapshot",
            "--no-cache",
        ])
        .output()
        .unwrap());
    let view: serde_json::Value = serde_json::from_str(&output).unwrap();
    assert_eq!(view["rev"].as_str().unwrap().len(), 16);
    assert!(!root.join("Saved").exists());
    assert_eq!(
        fs::read(root.join("Content/WBP_AnimTest.uasset")).unwrap(),
        WIDGET
    );
}

#[test]
fn explicit_revision_uses_the_matching_graph_selection() {
    let directory = tempfile::tempdir().unwrap();
    let root = directory.path();
    let asset = "Content/WBP_AnimTest.uasset";
    place(root, "Fixture.uproject", br#"{"FileVersion":3}"#);
    place(root, asset, WIDGET);
    let read = |graph, flags: &[&str]| -> serde_json::Value {
        let output = ok(cli(root).args([asset, graph]).args(flags).output().unwrap());
        serde_json::from_str(&output).unwrap()
    };
    let first = read("EventGraph", &["--snapshot"]);
    let rev = first["rev"].as_str().unwrap();
    let repeat = read("EventGraph", &["--since", rev]);
    assert_eq!(repeat["unchanged"], true);
    assert_eq!(repeat["base"], rev);
    let different_scope = read("EventGraph::Tick", &["--since", rev]);
    assert!(different_scope["nodes"].is_object());
    assert!(different_scope.get("base").is_none());
    let unknown = read("EventGraph", &["--since", "0000000000000000"]);
    assert_eq!(unknown, first);
}

#[test]
fn graph_batch_keeps_each_selection_on_its_own_revision() {
    let directory = tempfile::tempdir().unwrap();
    let root = directory.path();
    let asset = "Content/WBP_AnimTest.uasset";
    place(root, "Fixture.uproject", br#"{"FileVersion":3}"#);
    place(root, asset, WIDGET);
    let initial = ok(cli(root)
        .args([asset, "--snapshot", "EventGraph"])
        .output()
        .unwrap());
    let first: serde_json::Value = serde_json::from_str(&initial).unwrap();
    let rev = first["rev"].as_str().unwrap();
    let output = ok(cli(root)
        .args([
            asset,
            "--snapshot",
            "--graph-since",
            rev,
            "EventGraph",
            "EventGraph::Tick",
        ])
        .output()
        .unwrap());
    let rows: Vec<serde_json::Value> = output
        .lines()
        .map(|line| serde_json::from_str(line).unwrap())
        .collect();
    assert_eq!(rows.len(), 2);
    assert_eq!(rows[0]["unchanged"], true);
    assert_eq!(rows[0]["base"], rev);
    assert_eq!(rows[1]["scope"], "tick");
    assert_eq!(rows[1]["rev"], rev);
    assert_eq!(rows[1]["nodes"].as_object().unwrap().len(), 1);
    assert!(rows[1].get("base").is_none());
}

#[test]
fn patch_with_stale_expectation_leaves_input_and_output_untouched() {
    let directory = tempfile::tempdir().unwrap();
    let root = directory.path();
    place(root, "WBP_AnimTest.uasset", WIDGET);
    let package = rust_uasset::package::Package::from_bytes(WIDGET.to_vec()).unwrap();
    let pins = rust_uasset::edit::list_pins(&package, Some("EventGraph")).unwrap();
    let pins = serde_json::to_value(pins).unwrap();
    let pins = pins.as_array().unwrap();
    let delta = pins.iter().find(|pin| pin["pin"] == "InDeltaTime").unwrap();
    let patch = serde_json::json!({
        "graph": "EventGraph",
        "operations": [{"op":"set_default", "pin":delta["pin_id"], "expect":"stale literal", "value":"1.0"}],
    });
    place(root, "patch.json", patch.to_string().as_bytes());
    let result = cli(root)
        .args([
            "edit",
            "--patch",
            "patch.json",
            "--output",
            "new.uasset",
            "WBP_AnimTest.uasset",
        ])
        .output()
        .unwrap();
    assert!(!result.status.success());
    assert!(String::from_utf8_lossy(&result.stderr).contains("expected \"stale literal\""));
    assert_eq!(fs::read(root.join("WBP_AnimTest.uasset")).unwrap(), WIDGET);
    assert!(!root.join("new.uasset").exists());
}

#[test]
fn compact_patch_reads_short_ids_and_keeps_stale_value_checks() {
    let directory = tempfile::tempdir().unwrap();
    let root = directory.path();
    place(root, "WBP_AnimTest.uasset", WIDGET);
    let catalogue = ok(cli(root).arg("WBP_AnimTest.uasset").output().unwrap());
    let catalogue: serde_json::Value = serde_json::from_str(&catalogue).unwrap();
    assert!(
        catalogue["graphs"]
            .as_array()
            .unwrap()
            .contains(&serde_json::json!("EventGraph"))
    );
    let list = ok(cli(root)
        .args(["WBP_AnimTest.uasset", "EventGraph::Tick"])
        .output()
        .unwrap());
    let graph: serde_json::Value = serde_json::from_str(&list).unwrap();
    assert_eq!(graph["nodes"].as_object().unwrap().len(), 1);
    let combined = ok(cli(root)
        .args(["WBP_AnimTest.uasset", "EventGraph::Tick,K2Node_Event_1"])
        .output()
        .unwrap());
    let combined: serde_json::Value = serde_json::from_str(&combined).unwrap();
    assert_eq!(combined["nodes"].as_object().unwrap().len(), 2);
    let row = graph["nodes"]
        .as_object()
        .unwrap()
        .values()
        .flat_map(|node| node[1].as_array().unwrap())
        .find_map(|pin| {
            let (id, name) = pin[0].as_str().unwrap().split_once('.').unwrap();
            (name == "InDeltaTime").then_some(id)
        })
        .unwrap();
    assert!(row.starts_with('@'));

    let patch = serde_json::json!({
        "graph": "EventGraph",
        "ops": [["=", row, "stale literal", "1.0"]],
    });
    place(root, "patch.json", patch.to_string().as_bytes());
    let result = cli(root)
        .args(["edit", "--patch", "patch.json", "WBP_AnimTest.uasset"])
        .output()
        .unwrap();
    assert!(!result.status.success());
    assert!(String::from_utf8_lossy(&result.stderr).contains("expected \"stale literal\""));
    assert_eq!(fs::read(root.join("WBP_AnimTest.uasset")).unwrap(), WIDGET);
}

#[test]
fn numbered_patch_checks_base_and_keeps_pin_validation() {
    let directory = tempfile::tempdir().unwrap();
    let root = directory.path();
    let asset = "WBP_AnimTest.uasset";
    place(root, asset, WIDGET);
    let view = ok(cli(root)
        .args([asset, "EventGraph::Tick", "--numbered"])
        .output()
        .unwrap());
    let view: serde_json::Value = serde_json::from_str(&view).unwrap();
    assert_eq!(view["base"], blake3::hash(WIDGET).to_hex().as_str());
    let output = view["nodes"]
        .as_object()
        .unwrap()
        .values()
        .flat_map(|node| node[1].as_array().unwrap())
        .find_map(|pin| {
            let (id, name) = pin[0].as_str().unwrap().split_once('.').unwrap();
            (name == "InDeltaTime").then(|| id.parse::<usize>().unwrap())
        })
        .unwrap();
    let mut patch = serde_json::json!({
        "base": "00".repeat(32),
        "patches": [{"graph":"EventGraph", "=": [[output, "1.0"]]}],
    });
    let run = |patch: &serde_json::Value| {
        place(root, "patch.json", patch.to_string().as_bytes());
        cli(root)
            .args(["edit", "--patch", "patch.json", asset])
            .output()
            .unwrap()
    };
    let stale = run(&patch);
    assert!(!stale.status.success());
    assert!(String::from_utf8_lossy(&stale.stderr).contains("does not match the patch base"));
    patch["base"] = view["base"].clone();
    let invalid_pin = run(&patch);
    assert!(!invalid_pin.status.success());
    assert!(
        String::from_utf8_lossy(&invalid_pin.stderr).contains("not a standalone input literal")
    );
    assert_eq!(fs::read(root.join(asset)).unwrap(), WIDGET);
}

#[test]
fn known_pins_persist_across_invocations_and_reject_a_stale_snapshot() {
    let directory = tempfile::tempdir().unwrap();
    let root = directory.path();
    let asset = "Content/WBP_AnimTest.uasset";
    place(root, "Fixture.uproject", br#"{"FileVersion":3}"#);
    place(root, asset, WIDGET);
    let read = || cli(root).args([asset, "EventGraph"]).output().unwrap();
    assert_eq!(
        serde_json::from_str::<serde_json::Value>(&ok(read())).unwrap()["graph"],
        "EventGraph"
    );

    let selected = ok(cli(root)
        .args([asset, "EventGraph::K2Node_Event_2"])
        .output()
        .unwrap());
    assert_ne!(
        ok(cli(root)
            .args([asset, "EventGraph", "--snapshot"])
            .output()
            .unwrap()),
        selected
    );
    let cache = root.join("Saved/K2WorkbenchAsset/pins");
    let snapshots: Vec<_> = fs::read_dir(cache)
        .unwrap()
        .map(|entry| entry.unwrap().path())
        .filter(|path| path.extension().is_some_and(|ext| ext == "json"))
        .collect();
    assert_eq!(snapshots.len(), 2);
    let selected: serde_json::Value = serde_json::from_str(&selected).unwrap();
    assert_eq!(selected["scope"], "k2node_event_2");
    assert_eq!(
        selected["rev"],
        &blake3::hash(WIDGET).to_hex().as_str()[..16]
    );
    let repeat = ok(cli(root)
        .args([asset, "EventGraph::K2Node_Event_2"])
        .output()
        .unwrap());
    let repeat: serde_json::Value = serde_json::from_str(&repeat).unwrap();
    assert_eq!(repeat["unchanged"], true);

    let unchanged = ok(read());
    assert_eq!(
        serde_json::from_str::<serde_json::Value>(&unchanged).unwrap()["unchanged"],
        true
    );
    assert_eq!(ok(read()), unchanged);

    place(root, asset, TABLE);
    let stale = read();
    assert!(!stale.status.success());
    assert!(stale.stdout.is_empty());
    assert!(String::from_utf8_lossy(&stale.stderr).contains("no saved Blueprint"));
}

#[test]
fn preview_finds_staged_unstaged_and_untracked_blueprints_in_nested_project() {
    let directory = tempfile::tempdir().unwrap();
    let repository = directory.path();
    let project = repository.join("Nested Project");
    git(repository, &["init", "-q"]);
    place(&project, "Fixture.uproject", br#"{"FileVersion":3}"#);
    place(&project, "Content/Unstaged/WBP_AnimTest.uasset", b"before");
    place(&project, "Content/Deleted/WBP_AnimTest.uasset", WIDGET);
    git(repository, &["add", "--", "Nested Project"]);
    git(
        repository,
        &[
            "-c",
            "user.name=Fixture",
            "-c",
            "user.email=fixture@example.invalid",
            "-c",
            "commit.gpgsign=false",
            "-c",
            "core.hooksPath=",
            "commit",
            "-qm",
            "test fixture",
        ],
    );
    place(&project, "Content/Unstaged/WBP_AnimTest.uasset", WIDGET);
    fs::remove_file(project.join("Content/Deleted/WBP_AnimTest.uasset")).unwrap();
    place(&project, "Content/Staged/WBP_AnimTest.uasset", WIDGET);
    git(&project, &["add", "--", "Content/Staged"]);
    place(&project, "Content/DT_Table.uasset", TABLE);
    place(&project, "Plugins/Folder/CustomMount.uplugin", b"{}");
    place(
        &project,
        "Plugins/Folder/Content/Sub/WBP_AnimTest.uasset",
        WIDGET,
    );
    place(repository, "Other/Content/WBP_AnimTest.uasset", WIDGET);
    let result = ok(cli(&project)
        .args([
            "compile",
            "--project",
            "Fixture.uproject",
            "--changed",
            "--preview",
        ])
        .output()
        .unwrap());
    assert!(!project.join("Config/UserEngine.ini").exists());
    assert_eq!(
        fs::read(project.join("Fixture.uproject")).unwrap(),
        br#"{"FileVersion":3}"#
    );
    assert_eq!(
        result.lines().collect::<Vec<_>>(),
        [
            "/CustomMount/Sub/WBP_AnimTest.WBP_AnimTest",
            "/Game/Staged/WBP_AnimTest.WBP_AnimTest",
            "/Game/Unstaged/WBP_AnimTest.WBP_AnimTest",
        ]
    );
}

#[test]
fn graph_patch_preview_resolves_clipboard_files_from_patch_directory() {
    let fixture = tempfile::tempdir().unwrap();
    let root = fixture.path();
    place(root, "Example.uproject", b"{}");
    place(
        root,
        "requests/patch.json",
        br#"[["EventGraph",[["paste-file","fragments/branch.txt"]]]]"#,
    );
    let command = || {
        let mut command = cli(root);
        command.args([
            "compile",
            "--project",
            "Example.uproject",
            "--patch",
            "requests/patch.json",
            "/Game/BP_Example",
            "--preview",
        ]);
        command
    };

    let missing = command().output().unwrap();
    assert!(!missing.status.success());
    assert!(String::from_utf8_lossy(&missing.stderr).contains("branch.txt"));

    place(
        root,
        "requests/fragments/branch.txt",
        b"Begin Object\nEnd Object\n",
    );
    assert_eq!(
        ok(command().output().unwrap()).trim(),
        "/Game/BP_Example.BP_Example"
    );
    place(
        root,
        "requests/patch.json",
        br#"[["EventGraph",[["paste-file","fragments/branch.txt","gate"],["+","entry.then","gate.execute"]]]]"#,
    );
    assert_eq!(
        ok(command().output().unwrap()).trim(),
        "/Game/BP_Example.BP_Example"
    );
    assert_eq!(std::fs::read(root.join("Example.uproject")).unwrap(), b"{}");
}

#[test]
fn graph_patch_preview_checks_verbs_and_requires_revision_for_short_pin_ids() {
    let fixture = tempfile::tempdir().unwrap();
    let root = fixture.path();
    place(root, "Example.uproject", b"{}");
    let preview = |document: &[u8]| {
        place(root, "patch.json", document);
        cli(root)
            .args([
                "compile",
                "--project",
                "Example.uproject",
                "--preview",
                "--patch",
                "patch.json",
                "/Game/BP_Example",
            ])
            .output()
            .unwrap()
    };
    let unknown = preview(br#"[["EventGraph",[["misspelled","Something"]]]]"#);
    assert!(!unknown.status.success());
    assert!(String::from_utf8_lossy(&unknown.stderr).contains("unknown operation misspelled"));
    let unchecked = preview(br#"[["EventGraph",[["reset","@11223344"]]]]"#);
    assert!(!unchecked.status.success());
    assert!(String::from_utf8_lossy(&unchecked.stderr).contains("short pin ID needs rev"));
    assert_eq!(
        ok(preview(
            br#"{"rev":"abcdef0123456789","patches":[["EventGraph",[["reset","@11223344"]]]]}"#
        ))
        .trim(),
        "/Game/BP_Example.BP_Example"
    );
    assert!(!root.join("Saved").exists());
}

#[test]
fn graph_patch_accepts_stdin_and_resolves_fragments_from_the_working_directory() {
    let fixture = tempfile::tempdir().unwrap();
    let root = fixture.path();
    place(root, "project/Example.uproject", b"{}");
    place(root, "fragments/branch.txt", b"Begin Object\nEnd Object\n");

    let preview = |patch: &[u8]| {
        let mut child = cli(root)
            .args([
                "compile",
                "--project",
                "project/Example.uproject",
                "--patch",
                "-",
                "/Game/BP_Example",
                "--preview",
            ])
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .unwrap();
        child.stdin.take().unwrap().write_all(patch).unwrap();
        child.wait_with_output().unwrap()
    };

    let valid = br#"[["EventGraph",[["paste-file","fragments/branch.txt","gate"]]]]"#;
    assert_eq!(ok(preview(valid)).trim(), "/Game/BP_Example.BP_Example");

    let queued = br#"[["EventGraph",[["branch","gate"]]]]
[["EventGraph",[["+","entry.then","gate.execute"]]]]"#;
    assert_eq!(ok(preview(queued)).trim(), "/Game/BP_Example.BP_Example");

    let invalid_last = preview(
        br#"[["EventGraph",[["branch","gate"]]]]
[]"#,
    );
    assert!(!invalid_last.status.success());
    assert!(String::from_utf8_lossy(&invalid_last.stderr).contains("non-empty array"));

    let invalid = preview(b"[]");
    assert!(!invalid.status.success());
    assert!(String::from_utf8_lossy(&invalid.stderr).contains("non-empty array"));
    assert!(!root.join("project/Saved").exists());
}

#[test]
fn graph_patch_queue_validates_each_file_relative_to_its_own_directory() {
    let fixture = tempfile::tempdir().unwrap();
    let root = fixture.path();
    place(root, "Example.uproject", b"{}");
    let patch = br#"[["EventGraph",[["paste-file","branch.txt"]]]]"#;
    place(root, "one/patch.json", patch);
    place(root, "two/patch.json", patch);
    place(root, "two/branch.txt", b"Begin Object\nEnd Object\n");

    let preview = || {
        cli(root)
            .args([
                "compile",
                "--project",
                "Example.uproject",
                "--patch",
                "one/patch.json",
                "--patch",
                "two/patch.json",
                "/Game/BP_Example",
                "--preview",
            ])
            .output()
            .unwrap()
    };

    let missing = preview();
    assert!(!missing.status.success());
    assert!(
        String::from_utf8_lossy(&missing.stderr).contains("one/branch.txt")
            || String::from_utf8_lossy(&missing.stderr).contains(r"one\branch.txt")
    );

    place(root, "one/branch.txt", b"Begin Object\nEnd Object\n");
    assert_eq!(ok(preview()).trim(), "/Game/BP_Example.BP_Example");
    assert!(!root.join("Saved").exists());
}
