use serde::{Deserialize, Serialize};
use std::io::{self, BufRead, Write};
use std::path::Path;
use std::process::ExitCode;

mod asset_workflows;
mod commands;
mod compile;
mod git_asset;
mod live_editor;
mod patch_protocol;
mod patch_receipt;
mod patch_verify;
mod pin_cache;
mod pin_delta;
mod ue_python_config;

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

const HELP: &str = r#"uasset - compact Unreal Engine asset inspection

    uasset <asset> [<graph>[::<node or title>] ...] [--snapshot | --numbered | --summary] [--since REV] [--no-cache]
    uasset <asset> --snapshot [<graph> | --graph-since REV <graph>] ...
    uasset <asset> --report
    uasset backup <new-directory> <asset>...
    uasset diff [--detail pins|nodes] <before.uasset> <after.uasset> [<graph>...]
    uasset diff [--detail pins|nodes] --git <repo-dir> <asset.uasset> <before-ref> <after-ref> [<graph>...]
    uasset verify-saved < snapshots.json
    uasset edit --patch <FILE.json> [--output <COPY.uasset>] <Blueprint.uasset>
    uasset compile --project <FILE.uproject> [--editor-cmd <EXE>] [--patch <FILE.json|->]...
                   [--changed [--base REF] | [--list FILE] [<Blueprint>...]]
                   [--preview] [--no-save] [--timeout SECONDS] [--request-id ID]
    uasset compile --project <FILE.uproject> --request-status ID
    uasset compile --project <FILE.uproject> --actions <GRAPH> <QUERY> <Blueprint> [--pin ID] [--limit N]
    uasset compile --project <FILE.uproject> --setup

Reading a Blueprint lists its graphs. Naming a graph reads its compact pins or
shows what changed since the cached read. Add node names or titles after :: to
focus the view. Separate several with commas. Use ::* for the graph view and
--snapshot to see the current pins.

An edit patch can be one graph patch or an array of graph patches for the asset.
Use --numbered to get pin numbers and a base hash for the shorter patch format.
For compile, repeat --patch in queue order or use --patch - to read a stream of
patch documents from stdin. Saved patches compile and verify the saved graphs,
then return a single JSON status. Wrap graph rows in {"rev":"РІР‚В¦","patches":[РІР‚В¦]}
to require the revision returned by inspection and use its pin IDs in the patch.
"#;

fn main() -> ExitCode {
    let arguments: Vec<_> = std::env::args().skip(1).collect();
    if arguments.is_empty()
        || arguments
            .iter()
            .any(|arg| matches!(arg.as_str(), "-h" | "--help"))
    {
        print!("{HELP}");
        return ExitCode::SUCCESS;
    }

    let (command, parameters) = arguments.split_first().unwrap();
    let result = match command.as_str() {
        "-V" | "--version" => {
            println!("uasset {}", env!("CARGO_PKG_VERSION"));
            Ok(ExitCode::SUCCESS)
        }
        "compile" => compile::run(parameters),
        "worker" if parameters.is_empty() => worker().map(|()| ExitCode::SUCCESS),
        "verify-saved" if parameters.is_empty() => patch_verify::verify_json(io::stdin().lock())
            .map(|()| ExitCode::SUCCESS)
            .map_err(Into::into),
        "verify-saved" => Err("verify-saved reads a snapshot array from stdin".into()),
        "edit" => commands::edit(parameters).map(|()| ExitCode::SUCCESS),
        "backup" | "diff" => asset_workflow(command, parameters).map(|output| {
            println!("{output}");
            ExitCode::SUCCESS
        }),
        _ => read(&arguments, io::stdout().lock()).map(|()| ExitCode::SUCCESS),
    };
    match result {
        Ok(code) => code,
        Err(error) => {
            eprintln!("error: {error}");
            ExitCode::FAILURE
        }
    }
}

#[derive(Deserialize)]
#[serde(tag = "op", rename_all = "snake_case")]
enum WorkerRequest {
    Read {
        args: Vec<String>,
    },
    ReadBatch {
        args: Vec<String>,
    },
    AssetWorkflow {
        command: String,
        args: Vec<String>,
    },
    Verify {
        snapshots: Vec<patch_verify::SavedPackage>,
    },
    ReceiptStatus {
        project: std::path::PathBuf,
        id: String,
    },
}

#[derive(Serialize)]
#[serde(tag = "status", rename_all = "snake_case")]
enum WorkerReply {
    Ok { output: String },
    Error { error: String },
    Overflow,
}

fn worker() -> Result<()> {
    let mut out = io::BufWriter::new(io::stdout().lock());
    for line in io::stdin().lock().lines() {
        let line = line?;
        let request = serde_json::from_str::<WorkerRequest>(&line);
        let output_limit = if matches!(
            &request,
            Ok(WorkerRequest::ReadBatch { .. } | WorkerRequest::AssetWorkflow { .. })
        ) {
            8 * 1024 * 1024
        } else {
            512 * 1024
        };
        let result = match request {
            Ok(WorkerRequest::Read { args } | WorkerRequest::ReadBatch { args }) => {
                let mut bytes = Vec::new();
                read(&args, &mut bytes).and_then(|()| Ok(String::from_utf8(bytes)?))
            }
            Ok(WorkerRequest::Verify { snapshots }) => patch_verify::verify(&snapshots)
                .map(|()| String::new())
                .map_err(Into::into),
            Ok(WorkerRequest::AssetWorkflow { command, args }) => {
                asset_workflow(&command, &args).map(|result| result.to_string())
            }
            Ok(WorkerRequest::ReceiptStatus { project, id }) => {
                patch_receipt::project_status(&project, &id)
                    .and_then(|status| Ok(serde_json::to_string(&status)?))
            }
            Err(error) => Err(format!("invalid uasset worker request: {error}").into()),
        };
        let reply = match result {
            Ok(output) if output.len() <= output_limit => WorkerReply::Ok { output },
            Ok(_) => WorkerReply::Overflow,
            Err(error) => WorkerReply::Error {
                error: error.to_string(),
            },
        };
        serde_json::to_writer(&mut out, &reply)?;
        writeln!(out)?;
        out.flush()?;
    }
    Ok(())
}

fn asset_workflow(command: &str, args: &[String]) -> Result<serde_json::Value> {
    match command {
        "backup" => asset_workflows::backup(args),
        "diff" => asset_workflows::diff(args),
        _ => Err("Expected backup or diff.".into()),
    }
}

fn valid_revision(revision: &str) -> bool {
    matches!(revision.len(), 16 | 64) && revision.bytes().all(|byte| byte.is_ascii_hexdigit())
}

fn read(arguments: &[String], mut out: impl Write) -> Result<()> {
    use rust_uasset::edit::SummaryFields;
    let mut asset = None;
    let mut graphs = Vec::new();
    let mut use_cache = true;
    let mut report = false;
    let mut output = pin_cache::GraphOutput::Changes;
    let mut summary = None;
    let mut since = None;
    let mut fields = SummaryFields::All;
    let mut args = arguments.iter();
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--snapshot" if output != pin_cache::GraphOutput::Numbered => {
                output = pin_cache::GraphOutput::Snapshot;
            }
            "--snapshot" => {}
            "--numbered" => output = pin_cache::GraphOutput::Numbered,
            "--summary" => summary = Some(pin_cache::GraphOutput::Summary),
            "--canonical-summary" => summary = Some(pin_cache::GraphOutput::CanonicalSummary),
            "--fields" => {
                if fields != SummaryFields::All {
                    return Err("give one --fields selection".into());
                }
                fields = match args.next().map(String::as_str) {
                    Some("nodes") => SummaryFields::Nodes,
                    Some("links") => SummaryFields::Links,
                    Some("values") => SummaryFields::Values,
                    _ => return Err("--fields requires nodes, links or values".into()),
                };
            }
            "--since" => {
                let revision = args.next().ok_or("--since requires a revision")?;
                if since.is_some() || !valid_revision(revision) {
                    return Err("--since expects one 16- or 64-digit asset revision".into());
                }
                since = Some(revision.as_str());
            }
            "--graph-since" => {
                let revision = args.next().ok_or("--graph-since requires a revision")?;
                let graph = args.next().ok_or("--graph-since requires a graph")?;
                if !valid_revision(revision) || graph.starts_with('-') {
                    return Err(
                        "--graph-since expects a 16- or 64-digit revision and a graph".into(),
                    );
                }
                graphs.push((graph.as_str(), Some(revision.as_str())));
            }
            "--no-cache" => use_cache = false,
            "--report" => report = true,
            flag if flag.starts_with('-') => return Err(format!("unknown option {flag}").into()),
            path if asset.is_none() => asset = Some(Path::new(path)),
            graph => graphs.push((graph, None)),
        }
    }
    if let Some(summary) = summary {
        if graphs.is_empty() || report || output != pin_cache::GraphOutput::Changes {
            return Err("--summary requires a graph and cannot be combined with --report, --snapshot or --numbered".into());
        }
        output = summary;
    }
    if since.is_some()
        && (graphs.len() != 1
            || !use_cache
            || report
            || !matches!(
                output,
                pin_cache::GraphOutput::Changes
                    | pin_cache::GraphOutput::Summary
                    | pin_cache::GraphOutput::CanonicalSummary
            ))
    {
        return Err("--since requires one cached graph selection".into());
    }
    if graphs.iter().any(|(_, revision)| revision.is_some())
        && (since.is_some() || !use_cache || report || output != pin_cache::GraphOutput::Snapshot)
    {
        return Err("--graph-since requires cached pin reads with --snapshot".into());
    }
    if fields != SummaryFields::All && output != pin_cache::GraphOutput::CanonicalSummary {
        return Err("--fields requires --canonical-summary".into());
    }
    let asset = asset.ok_or("give the path to a .uasset or .umap file")?;
    if !asset
        .extension()
        .is_some_and(|ext| ext.eq_ignore_ascii_case("uasset") || ext.eq_ignore_ascii_case("umap"))
    {
        return Err("give the path to a .uasset or .umap file".into());
    }
    let asset = asset.canonicalize()?;
    if report {
        if !graphs.is_empty() || output != pin_cache::GraphOutput::Changes {
            return Err("--report renders the entire asset without graph or pin selection".into());
        }
        let asset = rust_uasset::Asset::open(&asset)?;
        let text = asset.to_text(&rust_uasset::render::Options::default());
        return out.write_all(text.as_bytes()).map_err(Into::into);
    }
    let mut reader = pin_cache::AssetRead::open(&asset, use_cache)?;
    if graphs.is_empty() {
        if output == pin_cache::GraphOutput::Numbered {
            return Err("--numbered requires a graph name".into());
        }
        writeln!(out, "{}", pin_cache::overview(&mut reader)?.trim_end())?;
    }
    for (argument, graph_revision) in graphs {
        let (graph, query) = argument
            .split_once("::")
            .map_or((argument, None), |(graph, query)| {
                (graph, Some(query.trim()))
            });
        if graph.is_empty() || query == Some("") {
            return Err("use a graph name or Graph::Node".into());
        }
        writeln!(
            out,
            "{}",
            pin_cache::graph(
                &mut reader,
                graph,
                query,
                output,
                graph_revision.or(since),
                fields
            )?
        )?;
    }
    Ok(())
}
