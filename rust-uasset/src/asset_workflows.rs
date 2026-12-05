use crate::Result;
use crate::pin_cache::{self, AssetRead};
use crate::pin_delta;
use serde_json::{Value, json};
use std::collections::{BTreeMap, BTreeSet};
use std::fs::{self, File, OpenOptions};
use std::io::{BufReader, Read, Write};
use std::path::{Path, PathBuf};

const SIDECARS: &[&str] = &["uexp", "ubulk", "uptnl", "m.ubulk"];

fn package_members(source: &Path) -> Vec<PathBuf> {
    let mut files = vec![source.to_path_buf()];
    files.extend(
        SIDECARS
            .iter()
            .map(|suffix| source.with_extension(suffix))
            .filter(|path| path.exists()),
    );
    files
}

fn content_root(asset: &Path) -> Option<&Path> {
    asset.ancestors().skip(1).find(|path| {
        path.file_name()
            .is_some_and(|name| name.eq_ignore_ascii_case("Content"))
    })
}

fn hash_file(path: &Path) -> Result<blake3::Hash> {
    let mut hasher = blake3::Hasher::new();
    hasher.update_reader(File::open(path)?)?;
    Ok(hasher.finalize())
}

fn copy_with_hash(source: &Path, output: &mut File) -> Result<blake3::Hash> {
    let mut input = BufReader::new(File::open(source)?);
    let mut hasher = blake3::Hasher::new();
    let mut buffer = [0; 64 * 1024];
    loop {
        let count = input.read(&mut buffer)?;
        if count == 0 {
            break;
        }
        output.write_all(&buffer[..count])?;
        hasher.update(&buffer[..count]);
    }
    output.flush()?;
    Ok(hasher.finalize())
}

struct PendingBackup {
    files: Vec<PathBuf>,
    directories: Vec<PathBuf>,
    keep: bool,
}

impl PendingBackup {
    fn create_dirs(&mut self, root: &Path, parent: &Path) -> Result<()> {
        let mut path = root.to_path_buf();
        for component in parent.strip_prefix(root)?.components() {
            path.push(component);
            if !self.directories.contains(&path) {
                fs::create_dir(&path)?;
                self.directories.push(path.clone());
            }
        }
        Ok(())
    }

    fn create_file(&mut self, target: &Path) -> Result<File> {
        let file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(target)?;
        self.files.push(target.to_path_buf());
        Ok(file)
    }
}

impl Drop for PendingBackup {
    fn drop(&mut self) {
        if self.keep {
            return;
        }
        for file in self.files.iter().rev() {
            let _ = fs::remove_file(file);
        }
        for directory in self.directories.iter().rev() {
            let _ = fs::remove_dir(directory);
        }
    }
}

pub fn backup(args: &[String]) -> Result<Value> {
    let (destination, assets) = args
        .split_first()
        .ok_or("Usage: uasset backup <new-directory> <asset>...")?;
    if assets.is_empty() {
        return Err("Supply at least one .uasset or .umap.".into());
    }
    let destination = std::path::absolute(destination)?;
    let parent = destination
        .parent()
        .ok_or("Backup destination needs a parent directory.")?
        .canonicalize()?;
    let directory = parent.join(
        destination
            .file_name()
            .ok_or("Missing backup directory name.")?,
    );
    if content_root(&directory).is_some()
        || directory
            .file_name()
            .is_some_and(|name| name.eq_ignore_ascii_case("Content"))
    {
        return Err("Choose a backup directory outside Content.".into());
    }
    let mut packages = BTreeMap::new();
    let mut files = BTreeMap::new();
    for asset in assets {
        let path = Path::new(asset).canonicalize()?;
        let extension = path
            .extension()
            .and_then(|value| value.to_str())
            .unwrap_or_default();
        if !(extension.eq_ignore_ascii_case("uasset") || extension.eq_ignore_ascii_case("umap"))
            || !path.is_file()
        {
            return Err(format!("Not a saved Unreal package: {}", path.display()).into());
        }
        if packages.contains_key(&path) {
            continue;
        }
        let mut header = [0; 64];
        let mut input = File::open(&path)?;
        let len = input.read(&mut header)?;
        if header[..len].starts_with(b"version https://git-lfs.github.com/spec/v1") {
            return Err(format!("Package is a Git LFS pointer: {}", path.display()).into());
        }
        let members = package_members(&path);
        for source in &members {
            if source.symlink_metadata()?.file_type().is_symlink() || !source.is_file() {
                return Err(format!("Not a regular package file: {}", source.display()).into());
            }
            let relative = match content_root(source) {
                Some(content) => source.strip_prefix(content)?,
                None => Path::new(source.file_name().ok_or("Missing package name.")?),
            };
            if let Some(previous) = files.insert(relative.to_path_buf(), source.clone()) {
                return Err(format!(
                    "Backup paths collide: {} and {}",
                    previous.display(),
                    source.display()
                )
                .into());
            }
        }
        packages.insert(path, members);
    }

    fs::create_dir(&directory)?;
    let mut pending = PendingBackup {
        files: Vec::new(),
        directories: vec![directory.clone()],
        keep: false,
    };
    let mut manifest = Vec::new();
    for (relative, source) in files {
        let target = directory.join(&relative);
        pending.create_dirs(
            &directory,
            target.parent().ok_or("Missing backup parent directory.")?,
        )?;
        let hash = copy_with_hash(&source, &mut pending.create_file(&target)?)?;
        if hash_file(&source)? != hash || hash_file(&target)? != hash {
            return Err(format!("Package changed during backup: {}", source.display()).into());
        }
        manifest.push(
            json!({ "file": relative, "source": source, "blake3": hash.to_hex().to_string() }),
        );
    }
    for (path, members) in &packages {
        if package_members(path) != *members {
            return Err(
                format!("Package sidecars changed during backup: {}", path.display()).into(),
            );
        }
    }
    let path = directory.join("manifest.json");
    serde_json::to_writer(pending.create_file(&path)?, &manifest)?;
    pending.keep = true;
    Ok(json!({ "manifest": path, "files": manifest.len() }))
}

fn graph_names(asset: &mut AssetRead<'_>) -> Result<BTreeSet<String>> {
    let overview: Value = serde_json::from_str(&pin_cache::overview(asset)?)?;
    let graphs = overview
        .get("graphs")
        .ok_or("A saved Blueprint is required.")?;
    Ok(serde_json::from_value(graphs.clone())?)
}

pub fn diff(args: &[String]) -> Result<Value> {
    let (full_nodes, args) = match args {
        [option, detail, rest @ ..] if option == "--detail" => match detail.as_str() {
            "pins" => (false, rest),
            "nodes" => (true, rest),
            _ => return Err("Diff detail must be pins or nodes.".into()),
        },
        _ => (false, args),
    };
    if let [flag, rest @ ..] = args {
        if flag == "--git" {
            let [directory, asset, before, after, selection @ ..] = rest else {
                return Err("Usage: uasset diff --git <repo-dir> <asset.uasset> <before-ref> <after-ref> [<graph>...]".into());
            };
            let (path, [before, after]) =
                crate::git_asset::pair(Path::new(directory), Path::new(asset), before, after)?;
            return diff_graphs(
                AssetRead::from_git(&path, before),
                AssetRead::from_git(&path, after),
                selection,
                full_nodes,
            );
        }
    }
    let [before, after, selection @ ..] = args else {
        return Err("Usage: uasset diff <before.uasset> <after.uasset> [<graph>...]".into());
    };
    diff_graphs(
        AssetRead::open(Path::new(before), true)?,
        AssetRead::open(Path::new(after), true)?,
        selection,
        full_nodes,
    )
}

fn diff_graphs(
    mut before: AssetRead<'_>,
    mut after: AssetRead<'_>,
    selection: &[String],
    full_nodes: bool,
) -> Result<Value> {
    let old = graph_names(&mut before)?;
    let new = graph_names(&mut after)?;
    let all: BTreeSet<_> = old.union(&new).map(String::as_str).collect();
    let requested = if selection.is_empty() {
        all.clone()
    } else {
        selection.iter().map(String::as_str).collect()
    };
    let mut changes = Vec::<Value>::new();
    for name in &requested {
        if !all.contains(name) {
            return Err(format!("Graph not found: {name}").into());
        }
        let (had, has) = (old.contains(*name), new.contains(*name));
        if !had || !has {
            changes.push(json!({ "graph": name, "state": if has { "added" } else { "removed" } }));
            continue;
        }
        let previous = pin_cache::saved_diff_snapshot(&mut before, name)?;
        let current = pin_cache::saved_diff_snapshot(&mut after, name)?;
        if let Some(delta) = pin_delta::compare_saved(name, &previous, &current, full_nodes)? {
            changes.push(delta);
        }
    }
    Ok(json!({ "compared": requested.len(), "changes": changes }))
}
