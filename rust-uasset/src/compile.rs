use std::collections::{BTreeMap, BTreeSet};
use std::env;
use std::fs;
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::process::{Command, ExitCode, Output, Stdio};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use rust_uasset::{edit, package::Package};
use serde::Deserialize;
use serde_json::{Value, json};

use crate::{live_editor, patch_protocol, patch_receipt, ue_python_config};

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

#[derive(Default)]
struct Args {
    project: Option<PathBuf>,
    editor: Option<PathBuf>,
    changed: bool,
    base: Option<String>,
    targets: Vec<String>,
    preview: bool,
    no_save: bool,
    timeout: Option<u64>,
    patches: Vec<PathBuf>,
    request_id: Option<String>,
    request_status: Option<String>,
    actions: Option<(String, String)>,
    pin: Option<String>,
    limit: Option<u8>,
    setup: bool,
}

fn parse_args(arguments: &[String]) -> Result<Args> {
    let mut result = Args::default();
    let mut args = arguments.iter();
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--project" => {
                result.project = Some(PathBuf::from(
                    args.next().ok_or("--project needs a .uproject file")?,
                ))
            }
            "--editor-cmd" => {
                result.editor = Some(PathBuf::from(
                    args.next().ok_or("--editor-cmd needs an executable")?,
                ))
            }
            "--changed" => result.changed = true,
            "--base" => result.base = Some(args.next().ok_or("--base needs a Git ref")?.to_owned()),
            "--list" => {
                let path = args.next().ok_or("--list needs a file")?;
                let list = fs::read_to_string(path)?;
                result.targets.extend(
                    list.trim_start_matches('\u{feff}')
                        .lines()
                        .map(str::trim)
                        .filter(|line| !line.is_empty() && !line.starts_with('#'))
                        .map(str::to_owned),
                );
            }
            "--patch" => {
                result.patches.push(PathBuf::from(
                    args.next()
                        .ok_or("--patch needs a JSON file or - for stdin")?,
                ));
            }
            "--request-id" => {
                result.request_id = Some(args.next().ok_or("--request-id needs a value")?.clone())
            }
            "--request-status" => {
                result.request_status =
                    Some(args.next().ok_or("--request-status needs an ID")?.clone())
            }
            "--actions" => {
                result.actions = Some((
                    args.next()
                        .ok_or("--actions needs a graph and search text")?
                        .clone(),
                    args.next().ok_or("--actions needs search text")?.clone(),
                ))
            }
            "--pin" => result.pin = Some(args.next().ok_or("--pin needs a pin address")?.clone()),
            "--limit" => result.limit = Some(args.next().ok_or("--limit needs a number")?.parse()?),
            "--setup" => result.setup = true,
            "--preview" => result.preview = true,
            "--no-save" => result.no_save = true,
            "--timeout" => {
                result.timeout = Some(args.next().ok_or("--timeout needs seconds")?.parse()?)
            }
            option if option.starts_with('-') => {
                return Err(format!("unknown compile option {option}").into());
            }
            _ => result.targets.push(arg.to_owned()),
        }
    }
    if result.request_status.is_some() || result.setup {
        if !(result.request_status.is_some() && result.setup)
            && result.targets.is_empty()
            && !result.changed
            && result.patches.is_empty()
            && result.actions.is_none()
            && result.request_id.is_none()
            && result.pin.is_none()
            && result.limit.is_none()
            && !result.no_save
            && !result.preview
            && result.base.is_none()
        {
            return Ok(result);
        }
        return Err("--setup and --request-status are for managing a project or a request".into());
    }
    if result.actions.is_some() {
        if result.changed
            || result.targets.len() != 1
            || !result.patches.is_empty()
            || result.preview
            || result.no_save
            || result.request_id.is_some()
            || result.limit.is_some_and(|limit| !(1..=25).contains(&limit))
        {
            return Err(
                "--actions requires one Blueprint and accepts --pin and --limit 1–25".into(),
            );
        }
    } else if result.pin.is_some() || result.limit.is_some() {
        return Err("--pin and --limit are for --actions".into());
    }
    if result.request_id.is_some()
        && (result.patches.is_empty() || result.no_save || result.preview)
    {
        return Err("--request-id is for a saved patch".into());
    }
    if result.changed == !result.targets.is_empty() {
        return Err("give either Blueprint paths / --list or --changed".into());
    }
    if !result.patches.is_empty() && (result.changed || result.targets.len() != 1) {
        return Err("--patch requires exactly one explicit Blueprint target".into());
    }
    if result
        .patches
        .iter()
        .filter(|path| path.as_path() == Path::new("-"))
        .count()
        > 1
    {
        return Err("stdin may be used for --patch only once".into());
    }
    if result.base.is_some() && !result.changed {
        return Err("--base requires --changed".into());
    }
    if result
        .timeout
        .is_some_and(|seconds| seconds == 0 || seconds > 86_400)
    {
        return Err("--timeout must be between 1 and 86400 seconds".into());
    }
    Ok(result)
}

fn canonical(path: &Path) -> Result<PathBuf> {
    let absolute = path.canonicalize()?;
    if cfg!(windows) {
        let name = absolute.to_string_lossy();
        if let Some(unc) = name.strip_prefix(r"\\?\UNC\") {
            return Ok(PathBuf::from(format!(r"\\{unc}")));
        }
        if let Some(drive) = name.strip_prefix(r"\\?\") {
            return Ok(PathBuf::from(drive));
        }
    }
    Ok(absolute)
}

fn git(project: &Path, args: &[&str]) -> Result<Output> {
    let output = Command::new("git")
        .current_dir(project)
        .args(args)
        .output()?;
    if !output.status.success() {
        return Err(format!(
            "git {}: {}",
            args.join(" "),
            String::from_utf8_lossy(&output.stderr).trim()
        )
        .into());
    }
    Ok(output)
}

fn changed(project: &Path, base: Option<&str>) -> Result<BTreeSet<PathBuf>> {
    let mut files = BTreeSet::new();
    let changes = match base {
        Some(reference) => {
            let commit = git(
                project,
                &[
                    "rev-parse",
                    "--verify",
                    "--end-of-options",
                    &format!("{reference}^{{commit}}"),
                ],
            )?;
            let commit = String::from_utf8(commit.stdout)?;
            vec![git(
                project,
                &[
                    "diff",
                    "--name-only",
                    "-z",
                    "--relative",
                    "--diff-filter=ACMRT",
                    commit.trim(),
                    "--",
                    "Content",
                    "Plugins",
                ],
            )?]
        }
        None => {
            let unstaged = git(
                project,
                &[
                    "diff",
                    "--name-only",
                    "-z",
                    "--relative",
                    "--diff-filter=ACMRT",
                    "--",
                    "Content",
                    "Plugins",
                ],
            )?;
            let staged = git(
                project,
                &[
                    "diff",
                    "--cached",
                    "--name-only",
                    "-z",
                    "--relative",
                    "--diff-filter=ACMRT",
                    "--",
                    "Content",
                    "Plugins",
                ],
            )?;
            vec![unstaged, staged]
        }
    };
    let untracked = git(
        project,
        &[
            "ls-files",
            "-z",
            "--others",
            "--exclude-standard",
            "--",
            "Content",
            "Plugins",
        ],
    )?;
    for change in changes.into_iter().chain([untracked]) {
        for file in String::from_utf8(change.stdout)?.split_terminator('\0') {
            let relative = PathBuf::from(file);
            if relative
                .extension()
                .is_some_and(|ext| ext.eq_ignore_ascii_case("uasset"))
            {
                let path = project.join(relative);
                if path.is_file() {
                    files.insert(path);
                }
            }
        }
    }
    Ok(files)
}

fn mounted_name(root: &Path, file: &Path, asset: &str) -> Result<String> {
    let path = canonical(file)?;
    let relative = path
        .strip_prefix(root)
        .map_err(|_| format!("asset is outside the project: {}", file.display()))?;
    let parts: Vec<_> = relative
        .iter()
        .map(|part| part.to_str().ok_or("asset path is not UTF-8"))
        .collect::<std::result::Result<_, _>>()?;
    let (mount, content) = match parts.as_slice() {
        ["Content", content @ ..] => ("Game", content),
        ["Plugins", plugin @ ..] => {
            let index = plugin
                .iter()
                .position(|part| *part == "Content")
                .ok_or("asset is outside a plugin Content directory")?;
            let plugin_dir: PathBuf = plugin[..index].iter().collect();
            let plugin_dir = root.join("Plugins").join(plugin_dir);
            let mut descriptors = fs::read_dir(plugin_dir)?
                .filter_map(|entry| entry.ok().map(|entry| entry.path()))
                .filter(|path| path.extension().is_some_and(|ext| ext == "uplugin"));
            let descriptor = descriptors
                .next()
                .ok_or("plugin Content has no .uplugin descriptor")?;
            if descriptors.next().is_some() {
                return Err("plugin Content has multiple .uplugin descriptors".into());
            }
            let plugin_name = descriptor
                .file_stem()
                .and_then(|part| part.to_str())
                .ok_or("invalid plugin name")?
                .to_owned();
            return Ok(format!(
                "/{plugin_name}/{}.{asset}",
                package_relative(&plugin[index + 1..])?
            ));
        }
        _ => return Err("asset must be in project Content or Plugins".into()),
    };
    Ok(format!("/{mount}/{}.{asset}", package_relative(content)?))
}

fn package_relative(parts: &[&str]) -> Result<String> {
    let file = parts.join("/");
    let (name, extension) = file.rsplit_once('.').ok_or("expected a .uasset path")?;
    if !extension.eq_ignore_ascii_case("uasset") {
        return Err("expected a .uasset path".into());
    }
    Ok(name.into())
}

fn selected(root: &Path, args: &Args) -> Result<BTreeSet<String>> {
    let mut paths = BTreeSet::new();
    let mut files = BTreeSet::new();
    if args.changed {
        files = changed(root, args.base.as_deref())?;
    } else {
        for target in &args.targets {
            if target.starts_with('/') && !target.to_ascii_lowercase().ends_with(".uasset") {
                let name = target
                    .rsplit('/')
                    .next()
                    .ok_or("invalid Unreal package path")?;
                if name.is_empty() || target.contains('\\') {
                    return Err(format!("invalid Unreal package path {target:?}").into());
                }
                paths.insert(if name.contains('.') {
                    target.clone()
                } else {
                    format!("{target}.{name}")
                });
            } else {
                let path = PathBuf::from(target);
                files.insert(if path.is_absolute() {
                    path
                } else {
                    root.join(path)
                });
            }
        }
    }
    for file in files {
        let data = fs::read(&file).map_err(|error| format!("{}: {error}", file.display()))?;
        if data.starts_with(b"version https://git-lfs.github.com/spec/v1") {
            return Err(format!(
                "{} is a Git LFS pointer. Fetch the asset before compiling",
                file.display()
            )
            .into());
        }
        let package =
            Package::from_bytes(data).map_err(|error| format!("{}: {error}", file.display()))?;
        let names = edit::blueprint_names(&package);
        if names.is_empty() && !args.changed {
            return Err(format!("{} is not a Blueprint", file.display()).into());
        }
        for name in names {
            paths.insert(mounted_name(root, &file, name)?);
        }
    }
    Ok(paths)
}

#[derive(Deserialize)]
struct EditorProcess {
    #[serde(rename = "ProcessId")]
    pid: u32,
    #[serde(rename = "Name")]
    name: String,
    #[serde(rename = "CommandLine")]
    command: Option<String>,
    #[serde(rename = "ExecutablePath")]
    executable: Option<PathBuf>,
}

fn processes() -> Result<Vec<EditorProcess>> {
    if !cfg!(windows) {
        return Err("automatic Unreal compiler selection currently supports Windows".into());
    }
    let script = r#"
[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
$ErrorActionPreference = 'Stop'
$editors = @(Get-CimInstance Win32_Process -Filter "Name = 'UnrealEditor.exe' OR Name = 'UnrealEditor-Cmd.exe'" |
   Select-Object ProcessId, Name, CommandLine, ExecutablePath)
ConvertTo-Json -InputObject $editors -Compress
"#;
    let output = Command::new("powershell.exe")
        .args(["-NoProfile", "-NonInteractive", "-Command", script])
        .output()?;
    if !output.status.success() {
        return Err(format!(
            "could not inspect Unreal Editor processes: {}",
            String::from_utf8_lossy(&output.stderr)
        )
        .into());
    }
    Ok(serde_json::from_slice(&output.stdout)?)
}

fn arguments(command: &str) -> Vec<String> {
    let mut args = Vec::new();
    let mut word = String::new();
    let mut quoted = false;
    for character in command.chars() {
        if character == '"' {
            quoted = !quoted;
        } else if character.is_whitespace() && !quoted {
            if !word.is_empty() {
                args.push(std::mem::take(&mut word));
            }
        } else {
            word.push(character);
        }
    }
    if !word.is_empty() {
        args.push(word);
    }
    args
}

pub(super) fn same_path(left: &Path, right: &Path) -> bool {
    left.to_string_lossy()
        .replace('\\', "/")
        .eq_ignore_ascii_case(&right.to_string_lossy().replace('\\', "/"))
}

fn process_may_use(process: &EditorProcess, project: &Path) -> bool {
    let Some(command) = &process.command else {
        return true;
    };
    let args = arguments(command);
    if args
        .iter()
        .any(|arg| arg.to_ascii_lowercase().ends_with(".uproject"))
    {
        return args
            .iter()
            .filter(|arg| arg.to_ascii_lowercase().ends_with(".uproject"))
            .any(|arg| {
                let path = Path::new(
                    arg.trim_start_matches("-project=")
                        .trim_start_matches("-Project="),
                );
                if path.is_absolute() {
                    canonical(path).is_ok_and(|path| same_path(&path, project))
                } else {
                    path.file_name()
                        .zip(project.file_name())
                        .is_some_and(|(a, b)| a.eq_ignore_ascii_case(b))
                }
            });
    }
    args.iter().skip(1).any(|arg| {
        project
            .file_stem()
            .is_some_and(|stem| stem.eq_ignore_ascii_case(arg))
    })
}

fn select_mode(project: &Path) -> Result<Option<EditorProcess>> {
    let mut matching = processes()?
        .into_iter()
        .filter(|process| process_may_use(process, project));
    let first = matching.next();
    if matching.next().is_some() {
        return Err("more than one Unreal process could be using this project".into());
    }
    if let Some(process) = &first {
        if !process.name.eq_ignore_ascii_case("UnrealEditor.exe") {
            return Err(format!(
                "an Unreal commandlet is already using this project (PID {})",
                process.pid
            )
            .into());
        }
    }
    Ok(first)
}

fn live_absolute_log(process: &EditorProcess) -> Option<PathBuf> {
    let args = arguments(process.command.as_deref()?);
    if args
        .iter()
        .any(|arg| arg.to_ascii_lowercase().starts_with("-log="))
    {
        return None; // -LOG= takes priority; the editor script searches its log directory.
    }
    args.iter()
        .filter_map(|arg| arg.split_once('='))
        .find(|(flag, _)| flag.eq_ignore_ascii_case("-abslog"))
        .map(|(_, value)| PathBuf::from(value))
        .filter(|file| file.is_absolute())
}

fn asset_mounts(root: &Path, paths: &BTreeSet<String>) -> Result<BTreeMap<String, PathBuf>> {
    let needed: BTreeSet<_> = paths
        .iter()
        .filter_map(|path| path.split('/').nth(1))
        .filter(|mount| *mount != "Game")
        .collect();
    let mut mounts = BTreeMap::from([("Game".to_owned(), root.join("Content"))]);
    let plugins = root.join("Plugins");
    if needed.is_empty() || !plugins.is_dir() {
        return Ok(mounts);
    }
    let mut folders = vec![plugins];
    while let Some(folder) = folders.pop() {
        let mut children = Vec::new();
        let mut is_plugin = false;
        for entry in fs::read_dir(&folder)? {
            let entry = entry?;
            let path = entry.path();
            let kind = entry.file_type()?;
            if kind.is_file()
                && path
                    .extension()
                    .is_some_and(|ext| ext.eq_ignore_ascii_case("uplugin"))
            {
                is_plugin = true;
                if let Some(name) = path
                    .file_stem()
                    .and_then(|part| part.to_str())
                    .filter(|name| needed.contains(name))
                {
                    if mounts
                        .insert(name.to_owned(), folder.join("Content"))
                        .is_some()
                    {
                        return Err(format!(
                            "multiple plugin descriptors found for the mount /{name}"
                        )
                        .into());
                    }
                }
            } else if kind.is_dir()
                && !kind.is_symlink()
                && !entry.file_name().to_string_lossy().starts_with('.')
            {
                children.push(path);
            }
        }
        if !is_plugin {
            folders.extend(children);
        }
    }
    Ok(mounts)
}

fn find_editor(explicit: Option<&Path>, project: &Path) -> Result<PathBuf> {
    if let Some(path) = explicit
        .map(PathBuf::from)
        .or_else(|| env::var_os("UNREAL_EDITOR_CMD").map(PathBuf::from))
    {
        return canonical(&path);
    }
    let descriptor = fs::read_to_string(project)?;
    let project_meta: Value = serde_json::from_str(descriptor.trim_start_matches('\u{feff}'))?;
    let association = project_meta
        .get("EngineAssociation")
        .and_then(Value::as_str)
        .unwrap_or_default();
    let mut installs = Vec::new();
    if let Some(root) = env::var_os("UE_ROOT") {
        installs.push(PathBuf::from(root));
    }
    if let Some(program_data) = env::var_os("ProgramData") {
        let epic = Path::new(&program_data).join("Epic/UnrealEngineLauncher/LauncherInstalled.dat");
        if let Ok(data) = fs::read(epic) {
            if let Ok(Value::Object(info)) = serde_json::from_slice::<Value>(&data) {
                if let Some(Value::Array(entries)) = info.get("InstallationList") {
                    let app = format!("UE_{association}");
                    installs.extend(
                        entries
                            .iter()
                            .filter(|entry| entry["AppName"].as_str() == Some(&app))
                            .filter_map(|entry| {
                                entry["InstallLocation"].as_str().map(PathBuf::from)
                            }),
                    );
                }
            }
        }
    }
    if let Some(program_files) = env::var_os("ProgramFiles") {
        installs.push(Path::new(&program_files).join(format!("Epic Games/UE_{association}")));
    }
    for location in installs {
        let editor = location.join("Engine/Binaries/Win64/UnrealEditor-Cmd.exe");
        if editor.is_file() {
            return canonical(&editor);
        }
    }
    Err("could not locate UnrealEditor-Cmd.exe. Use --editor-cmd or UNREAL_EDITOR_CMD".into())
}

pub(crate) fn lock_project(root: &Path) -> Result<(PathBuf, fs::File)> {
    let queue = root.join("Saved/K2WorkbenchAsset");
    fs::create_dir_all(&queue)?;
    let lock = fs::OpenOptions::new()
        .create(true)
        .truncate(false)
        .write(true)
        .open(queue.join("compile.lock"))?;
    fs2::FileExt::try_lock_exclusive(&lock)
        .map_err(|error| format!("another uasset operation is using this project: {error}"))?;
    Ok((queue, lock))
}

pub fn run(arguments: &[String]) -> Result<ExitCode> {
    let args = parse_args(arguments)?;
    let verify_saved = !args.patches.is_empty() && !args.no_save && !args.preview;
    match run_compile(args, verify_saved) {
        Err(error) if verify_saved => patch_status(
            json!({"ok": false, "phase":"prepare", "state":"none", "error": error.to_string()}),
            ExitCode::FAILURE,
        ),
        outcome => outcome,
    }
}

fn patch_status(status: Value, exit: ExitCode) -> Result<ExitCode> {
    let mut output = io::stdout().lock();
    serde_json::to_writer(&mut output, &status)?;
    writeln!(output)?;
    Ok(exit)
}

fn run_compile(args: Args, verify_saved: bool) -> Result<ExitCode> {
    let project = canonical(
        args.project
            .as_deref()
            .ok_or("compile requires --project <FILE.uproject>")?,
    )?;
    if !project.is_file()
        || !project
            .extension()
            .is_some_and(|ext| ext.eq_ignore_ascii_case("uproject"))
    {
        return Err("--project must identify a .uproject file".into());
    }
    let root = project.parent().unwrap();
    if let Some(id) = &args.request_status {
        let queue = root.join("Saved/K2WorkbenchAsset");
        let receipt = patch_receipt::Receipt::existing(&queue, id)?;
        let project_lock = lock_project(root).ok();
        return show_receipt(receipt.status(project_lock.is_some())?);
    }
    if args.setup {
        let (_, _lock) = lock_project(root)?;
        let changed = ue_python_config::configure(&project)?;
        return patch_status(json!({"ok":true,"configured":changed}), ExitCode::SUCCESS);
    }
    let paths = selected(root, &args)?;
    let patch = patch_protocol::read(&args.patches)?;
    if paths.is_empty() {
        if verify_saved {
            return Err("no Blueprint selected for the patch".into());
        }
        println!("No changed Blueprints");
        return Ok(ExitCode::SUCCESS);
    }
    if args.preview {
        for path in paths {
            println!("{path}");
        }
        return Ok(ExitCode::SUCCESS);
    }

    let identity = if let Some(patch) = &patch {
        let data = json!({"paths": paths, "patch": patch.rows, "revision": patch.revision});
        Some(json!(
            blake3::hash(&serde_json::to_vec(&data)?).to_hex().as_str()
        ))
    } else {
        None
    };
    let project_lock = lock_project(root);
    if project_lock.is_err() && verify_saved {
        if let Some(id) = &args.request_id {
            let queue = root.join("Saved/K2WorkbenchAsset");
            if let Ok(receipt) = patch_receipt::Receipt::existing(&queue, id) {
                receipt.matches(identity.as_ref().unwrap())?;
                return show_receipt(receipt.status(false)?);
            }
        }
    }
    let (queue, _lock) = project_lock?;
    let available = patch_receipt::worker_available(&queue)?;
    let receipt = if verify_saved {
        let digest = identity.as_ref().unwrap();
        if !available {
            if let Some(id) = &args.request_id {
                if let Ok(receipt) = patch_receipt::Receipt::existing(&queue, id) {
                    receipt.matches(digest)?;
                    return show_receipt(receipt.status(true)?);
                }
            }
            return Err("another uasset request is still running in Unreal".into());
        }
        let (receipt, fresh) =
            patch_receipt::Receipt::begin(&queue, args.request_id.as_deref(), digest)?;
        if !fresh {
            return show_receipt(receipt.status(true)?);
        }
        Some(receipt)
    } else {
        if !available {
            return Err("another uasset request is still running in Unreal".into());
        }
        None
    };
    match (
        run_unreal(
            args,
            &project,
            &queue,
            &paths,
            patch.as_ref(),
            receipt.as_ref(),
        ),
        receipt,
    ) {
        (Err(error), Some(receipt)) => {
            let result = if receipt.dir.join("request.json").exists() {
                receipt.unknown(&error.to_string())
            } else {
                receipt.finish(json!({"ok":false, "phase":"prepare", "state":"none", "error":error.to_string()}))?
            };
            show_receipt(result)
        }
        (outcome, _) => outcome,
    }
}

fn show_receipt(result: Value) -> Result<ExitCode> {
    let exit = if result["ok"] == true {
        ExitCode::SUCCESS
    } else {
        ExitCode::FAILURE
    };
    patch_status(result, exit)
}

fn run_unreal(
    args: Args,
    project: &Path,
    queue: &Path,
    paths: &BTreeSet<String>,
    patch: Option<&patch_protocol::Patch>,
    receipt: Option<&patch_receipt::Receipt>,
) -> Result<ExitCode> {
    let root = project.parent().unwrap();
    let verify_saved = receipt.is_some();
    let native = live_editor::connect(queue, project)?;
    let live = if native.is_none() {
        select_mode(project)?
    } else {
        None
    };
    let configured =
        live.is_some() && args.actions.is_none() && ue_python_config::configure(&project)?;
    if configured && !verify_saved {
        eprintln!(
            "Configured built-in Unreal Python for {}",
            project.display()
        );
    }

    let timeout = Duration::from_secs(args.timeout.unwrap_or(600));
    let deadline = Instant::now() + timeout;
    let mut session = if receipt.is_none() {
        Some(
            tempfile::Builder::new()
                .prefix("compile-")
                .tempdir_in(queue)?,
        )
    } else {
        None
    };
    let directory = receipt
        .map(|receipt| receipt.dir.as_path())
        .unwrap_or_else(|| session.as_ref().unwrap().path());
    let id = directory.file_name().unwrap().to_string_lossy();
    let driver_log = queue.join(format!("{id}.driver.log"));
    let engine_log = queue.join(format!("{id}.log"));
    let request_path = directory.join("request.json");
    let response_path = directory.join("response.json");
    let worker_path = directory.join("compile_blueprints.py");
    let mode = if native.is_some() || live.is_some() {
        "live"
    } else {
        "headless"
    };
    let log_path = match &live {
        Some(process) => live_absolute_log(process),
        None => Some(engine_log.clone()),
    };
    let request = json!({
        "project": project,
        "paths": paths,
        "mounts": if native.is_some() { BTreeMap::new() } else { asset_mounts(root, paths)? },
        "save": !args.no_save && args.actions.is_none(),
        "deadline": (SystemTime::now() + timeout).duration_since(UNIX_EPOCH)?.as_secs_f64(),
        "pid": native.as_ref().map(|editor| editor.pid).or_else(|| live.as_ref().map(|process| process.pid)),
        "mode": mode,
        "log": log_path,
        "response": response_path,
        "patch": patch.map(|patch| &patch.rows),
        "revision": patch.map(|patch| patch.revision.as_str()),
        "request_id": receipt.map(|receipt| receipt.id.as_str()),
        "phase_path": receipt.map(|receipt| receipt.dir.join("phase")),
        "worker_lock": patch_receipt::project_worker_lock(queue),
        "actions": args.actions.as_ref().map(|(graph, query)| json!({
            "graph": graph, "query": query, "pin": args.pin.as_deref().unwrap_or(""), "limit":args.limit.unwrap_or(6)
        })),
    });
    if let Some(editor) = native {
        fs::write(&request_path, serde_json::to_vec(&request)?)?;
        // Opening the session through the pipe is the commit point for transport selection.
        // A stopped client can still have submitted work; only the receipt can resolve that case.
        editor.submit(&id)?;
        loop {
            if response_path.is_file() {
                if let Some(receipt) = receipt {
                    return show_receipt(receipt.status(true)?);
                }
                let response = fs::read(&response_path)?;
                return render_reply(&args, project, mode, &response);
            }
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() {
                if let Some(receipt) = receipt {
                    return show_receipt(receipt.status(true)?);
                }
                if let Some(session) = session.take() {
                    let _ = session.keep();
                }
                return Err(
                    "live compile timed out; Unreal may still be processing the request".into(),
                );
            }
            thread::sleep(remaining.min(Duration::from_millis(4)));
        }
    }

    fs::write(
        &worker_path,
        include_str!("../unreal/compile_blueprints.py"),
    )?;

    let mut command = if let Some(process) = &live {
        let engine = process
            .executable
            .as_deref()
            .and_then(|exe| exe.ancestors().nth(3))
            .ok_or("could not resolve the Unreal installation of the running editor")?;
        let python = engine.join("Binaries/ThirdParty/Python3/Win64/python.exe");
        let remote_module = engine
            .join("Plugins/Experimental/PythonScriptPlugin/Content/Python/remote_execution.py");
        if !python.is_file() || !remote_module.is_file() {
            return Err(format!(
                "the running editor's built-in Python files are missing at {}",
                engine.display()
            )
            .into());
        }
        let remote_driver = directory.join("remote_compile.py");
        fs::write(&remote_driver, include_str!("../unreal/remote_compile.py"))?;
        let mut command = Command::new(python);
        command
            .arg(remote_driver)
            .arg(engine)
            .arg(&request_path)
            .arg(&worker_path);
        if !verify_saved {
            eprintln!("Compiling in open Unreal Editor (PID {})", process.pid);
        }
        command
    } else {
        let editor = find_editor(args.editor.as_deref(), &project)?;
        let mut command = Command::new(editor);
        command
            .arg(&project)
            .arg("-run=pythonscript")
            .arg("-EnablePlugins=PythonScriptPlugin")
            .arg("-script=__import__('runpy').run_path(__import__('os').environ['RUST_UASSET_WORKER'])")
            .arg(format!("-abslog={}", engine_log.display()))
            .args([
                "-unattended",
                "-nullrhi",
                "-NoSound",
                "-NoSplash",
                "-NoCrashReporter",
                "-stdout",
            ])
            .env("RUST_UASSET_REQUEST", &request_path)
            .env("RUST_UASSET_WORKER", &worker_path);
        if !verify_saved {
            eprintln!(
                "Compiling with UnrealEditor-Cmd. Log: {}",
                engine_log.display()
            );
        }
        command
    };
    let stdout = fs::File::create(&driver_log)?;
    let stderr = stdout.try_clone()?;
    fs::write(&request_path, serde_json::to_vec(&request)?)?;
    let mut child = match command
        .current_dir(root)
        .stdout(Stdio::from(stdout))
        .stderr(Stdio::from(stderr))
        .spawn()
    {
        Ok(child) => child,
        Err(error) => {
            let _ = fs::remove_file(&request_path);
            return Err(error.into());
        }
    };
    let status = loop {
        if let Some(status) = child.try_wait()? {
            break status;
        }
        if Instant::now() >= deadline {
            if let Some(receipt) = receipt {
                let result = receipt.status(true)?;
                let _ = child.kill();
                let _ = child.wait();
                return show_receipt(result);
            }
            let _ = child.kill();
            let _ = child.wait();
            return Err(format!(
                "{mode} compile timed out. Driver log: {}",
                driver_log.display()
            )
            .into());
        }
        thread::sleep(Duration::from_millis(100));
    };

    if let Some(receipt) = receipt {
        let result = if response_path.is_file() {
            receipt.status(true)?
        } else {
            let details = fs::read_to_string(&driver_log).unwrap_or_default();
            let last_line = details
                .lines()
                .rev()
                .find(|line| !line.trim().is_empty())
                .unwrap_or("no worker output");
            receipt.unknown(&format!(
                "Unreal returned no result ({status}): {last_line}. Log: {}",
                driver_log.display()
            ))
        };
        return show_receipt(result);
    }
    let response = fs::read(&response_path).map_err(|error| {
        let details = fs::read_to_string(&driver_log).unwrap_or_default();
        let last_line = details.lines().rev().find(|line| !line.trim().is_empty()).unwrap_or("no driver output");
        format!("Unreal returned no compile result ({error}, process {status}): {last_line}. Driver log: {}", driver_log.display())
    })?;
    let result = render_reply(&args, project, mode, &response)?;
    if !status.success() {
        return Err(format!(
            "Unreal exited with {status} after reporting compiler results. Driver log: {}",
            driver_log.display()
        )
        .into());
    }
    Ok(result)
}

fn render_reply(args: &Args, project: &Path, mode: &str, response: &[u8]) -> Result<ExitCode> {
    let result: Value = serde_json::from_slice(response)?;
    if !result["project"]
        .as_str()
        .is_some_and(|name| same_path(Path::new(name), project))
        || result["mode"].as_str() != Some(mode)
    {
        return Err("compile result came from an unexpected project or mode".into());
    }
    if args.actions.is_some() {
        if result["success"] == true {
            return patch_status(
                json!({"actions":result["actions"], "more":result["more"]}),
                ExitCode::SUCCESS,
            );
        }
        return Err(result["error"]
            .as_str()
            .unwrap_or("could not discover node actions")
            .into());
    }
    if !args.patches.is_empty() {
        serde_json::to_writer(io::stdout().lock(), &result)?;
    } else {
        io::stdout().write_all(response)?;
    }
    println!();
    if result["success"].as_bool() != Some(true) {
        return Err(result["error"]
            .as_str()
            .unwrap_or("at least one Blueprint could not be compiled or saved")
            .into());
    }
    Ok(ExitCode::SUCCESS)
}
