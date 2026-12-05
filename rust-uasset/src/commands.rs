use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};

use rust_uasset::{edit, package::Package};

pub fn edit(arguments: &[String]) -> Result<(), Box<dyn std::error::Error>> {
    let mut args = arguments.iter();
    let mut path = None;
    let mut output = None;
    let mut patch = None;
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--patch" => patch = Some(Path::new(args.next().ok_or("--patch needs a file")?)),
            "-o" | "--output" => {
                output = Some(Path::new(args.next().ok_or("--output needs a file")?))
            }
            flag if flag.starts_with('-') => {
                return Err(format!("unknown edit option {flag}").into());
            }
            _ if path.is_none() => path = Some(Path::new(arg)),
            _ => return Err("give exactly one Blueprint asset".into()),
        }
    }

    let path = path
        .ok_or("give the path to a Blueprint .uasset")?
        .canonicalize()?;
    if !path
        .extension()
        .is_some_and(|ext| ext.eq_ignore_ascii_case("uasset"))
    {
        return Err("edit requires a .uasset file".into());
    }

    let _project_lock = if output.is_none() {
        project_root(&path, true)?
            .map(super::compile::lock_project)
            .transpose()?
    } else {
        None
    };
    if let Some((queue, _)) = &_project_lock {
        if !super::patch_receipt::worker_available(queue)? {
            return Err("another uasset request is still running in Unreal".into());
        }
    }
    let package = Package::from_bytes(fs::read(&path)?)?;
    for extension in ["uexp", "ubulk", "uptnl"] {
        if path.with_extension(extension).exists() {
            return Err(format!(
                "unsupported sidecar: {}",
                path.with_extension(extension).display()
            )
            .into());
        }
    }
    let spec = fs::read_to_string(patch.ok_or("edit requires --patch FILE")?)?;
    let spec = spec.trim_start_matches('\u{feff}').trim_start();
    let updated = if spec.starts_with('[') {
        let patches: Vec<edit::Patch> = serde_json::from_str(spec)?;
        edit::apply_batch(&package, &patches)?
    } else if serde_json::from_str::<serde_json::Value>(spec)?
        .get("base")
        .is_some()
    {
        let batch: edit::NumberedBatch = serde_json::from_str(spec)?;
        edit::apply_numbered_batch(&package, &batch)?
    } else {
        let patch: edit::Patch = serde_json::from_str(spec)?;
        edit::apply(&package, &patch)?
    };
    let target: PathBuf = output.unwrap_or(&path).to_path_buf();
    if !target
        .extension()
        .is_some_and(|ext| ext.eq_ignore_ascii_case("uasset"))
    {
        return Err("--output must name a .uasset file".into());
    }
    if output.is_none() && updated == package.data {
        println!("{}: requested values already present", path.display());
        return Ok(());
    }
    let folder = target
        .parent()
        .filter(|parent| !parent.as_os_str().is_empty())
        .unwrap_or(Path::new("."));
    let mut temporary = tempfile::NamedTempFile::new_in(folder)?;
    temporary.write_all(&updated)?;
    temporary.as_file().sync_all()?;
    if output.is_some() {
        temporary.persist_noclobber(&target)?;
    } else {
        if fs::read(&path)? != package.data {
            return Err("the asset changed on disk while the patch was being prepared".into());
        }
        let permissions = fs::metadata(&path)?.permissions();
        if permissions.readonly() {
            return Err(
                "the asset is read-only. Check it out first or write a separate --output file"
                    .into(),
            );
        }
        temporary.as_file().set_permissions(permissions)?;
        temporary.persist(&target)?;
    }
    println!("{}: updated, compile required", target.display());
    Ok(())
}

pub(super) fn project_root(
    path: &Path,
    mounted_only: bool,
) -> Result<Option<&Path>, std::io::Error> {
    for parent in path.ancestors().skip(1) {
        if mounted_only
            && !path.starts_with(parent.join("Content"))
            && !path.starts_with(parent.join("Plugins"))
        {
            continue;
        }
        for entry in fs::read_dir(parent)? {
            let path = entry?.path();
            if path
                .extension()
                .is_some_and(|ext| ext.eq_ignore_ascii_case("uproject"))
                && path.is_file()
            {
                return Ok(Some(parent));
            }
        }
    }
    Ok(None)
}
