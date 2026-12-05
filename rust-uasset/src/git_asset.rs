use crate::Result;
use sha2::{Digest, Sha256};
use std::fs;
use std::io::{BufRead, Cursor, Seek, Write};
use std::path::{Component, Path, PathBuf};
use std::process::{Command, Output, Stdio};

const POINTER_HEADER: &[u8] = b"version https://git-lfs.github.com/spec/v1";

fn git(directory: &Path) -> Command {
    let mut command = Command::new("git");
    command
        .arg("-C")
        .arg(directory)
        .env("GIT_OPTIONAL_LOCKS", "0")
        .env("GIT_TERMINAL_PROMPT", "0");
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        command.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    }
    command
}

fn stdout(command: &mut Command, operation: &str) -> Result<Vec<u8>> {
    let Output {
        status,
        stdout,
        stderr,
    } = command
        .output()
        .map_err(|error| format!("{operation}: could not run Git: {error}"))?;
    if !status.success() {
        let detail = String::from_utf8_lossy(&stderr);
        return Err(format!("{operation} ({status}): {}", detail.trim()).into());
    }
    Ok(stdout)
}

fn checked_path(root: &Path, path: &Path) -> Result<String> {
    let relative = if path.is_absolute() {
        path.strip_prefix(root)
            .map_err(|_| "Asset must be inside the Git worktree.")?
    } else {
        path
    };
    if !relative
        .extension()
        .is_some_and(|ext| ext.eq_ignore_ascii_case("uasset"))
    {
        return Err("Supply a Git path to a .uasset file.".into());
    }
    let parts = relative.components().map(|component| match component {
        Component::Normal(name) => name
            .to_str()
            .filter(|name| !name.contains(['\n', '\r', '\0', ':']))
            .ok_or("Invalid Git asset path."),
        _ => Err("Use an asset path relative to the Git worktree without parent components."),
    });
    Ok(parts.collect::<std::result::Result<Vec<_>, _>>()?.join("/"))
}

fn revision_spec(revision: &str, path: &str) -> Result<String> {
    if revision.is_empty() || revision.contains(['\n', '\r', '\0', ':']) {
        return Err("Supply a commit, tag or branch as each Git revision.".into());
    }
    Ok(format!("{revision}^{{commit}}:{path}"))
}

fn read_blob(output: &mut Cursor<Vec<u8>>, revision: &str, path: &str) -> Result<Vec<u8>> {
    let mut header = String::new();
    output.read_line(&mut header)?;
    let fields = header.split_whitespace().collect::<Vec<_>>();
    if fields.last() == Some(&"missing") {
        return Err(format!("Git revision {revision} or its asset {path} was not found.").into());
    }
    let [_, "blob", size] = fields.as_slice() else {
        return Err(format!("Git did not return a file for {revision}:{path}.").into());
    };
    let size = size.parse::<usize>()?;
    let start = output.position() as usize;
    let end = start.checked_add(size).ok_or("Invalid Git object size.")?;
    if output.get_ref().get(end) != Some(&b'\n') {
        return Err("Git returned a truncated object.".into());
    }
    let bytes = output.get_ref()[start..end].to_vec();
    output.set_position((end + 1) as u64);
    Ok(bytes)
}

struct LfsPointer {
    oid: String,
    size: usize,
}

impl LfsPointer {
    fn read(bytes: &[u8]) -> Result<Option<Self>> {
        if !bytes.starts_with(POINTER_HEADER) {
            return Ok(None);
        }
        let text = std::str::from_utf8(bytes)?;
        let mut lines = text.lines();
        let _ = lines.next();
        let oid = lines
            .next()
            .and_then(|line| line.strip_prefix("oid sha256:"))
            .filter(|value| value.len() == 64 && value.bytes().all(|byte| byte.is_ascii_hexdigit()))
            .ok_or("Unsupported or invalid Git LFS pointer OID.")?;
        let size = lines
            .next()
            .and_then(|line| line.strip_prefix("size "))
            .ok_or("Missing Git LFS pointer size.")?
            .parse()?;
        Ok(Some(Self {
            oid: oid.to_ascii_lowercase(),
            size,
        }))
    }

    fn verify(&self, contents: Vec<u8>) -> Result<Vec<u8>> {
        if contents.len() != self.size || format!("{:x}", Sha256::digest(&contents)) != self.oid {
            return Err(format!(
                "Git LFS content failed size or SHA-256 verification for {}.",
                self.oid
            )
            .into());
        }
        Ok(contents)
    }

    fn in_store(&self, media: &Path) -> PathBuf {
        media
            .join(&self.oid[..2])
            .join(&self.oid[2..4])
            .join(&self.oid)
    }
}

fn lfs_media(root: &Path) -> Result<PathBuf> {
    let settings = stdout(
        git(root).args(["lfs", "env"]),
        "Git LFS is required for this asset",
    )?;
    let media = std::str::from_utf8(&settings)?
        .lines()
        .find_map(|line| line.strip_prefix("LocalMediaDir="))
        .filter(|value| !value.is_empty())
        .ok_or("Git LFS did not report its local object directory.")?;
    Ok(PathBuf::from(media))
}

fn lfs_contents(
    root: &Path,
    default_media: &Path,
    configured_media: &mut Option<PathBuf>,
    path: &str,
    blob: Vec<u8>,
    pointer: LfsPointer,
) -> Result<Vec<u8>> {
    // The verified OID identifies the same bytes across stores. Resolve custom Git LFS
    // settings only when the usual store has no valid object.
    if let Ok(contents) = fs::read(pointer.in_store(default_media)) {
        if let Ok(contents) = pointer.verify(contents) {
            return Ok(contents);
        }
    }
    let media = match configured_media {
        Some(media) => media,
        None => configured_media.insert(lfs_media(root)?),
    };
    let local = pointer.in_store(media);
    match fs::read(local) {
        Ok(contents) => return pointer.verify(contents),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
        Err(error) => return Err(error.into()),
    }

    let mut input = tempfile::tempfile()?;
    input.write_all(&blob)?;
    input.rewind()?;
    let mut command = git(root);
    command
        .args([
            "-c",
            "lfs.fetchinclude=",
            "-c",
            "lfs.fetchexclude=",
            "-c",
            "lfs.skipdownloaderrors=false",
            "lfs",
            "smudge",
            "--",
            path,
        ])
        .env_remove("GIT_LFS_SKIP_SMUDGE")
        .env_remove("GIT_LFS_SKIP_DOWNLOAD_ERRORS")
        .stdin(Stdio::from(input));
    let contents = stdout(
        &mut command,
        &format!("Could not retrieve Git LFS object {}", pointer.oid),
    )?;
    pointer.verify(contents)
}

/// Read committed files and hydrate LFS pointers using Git's configured object store.
pub fn pair(
    directory: &Path,
    asset: &Path,
    before: &str,
    after: &str,
) -> Result<(PathBuf, [Vec<u8>; 2])> {
    let locations = stdout(
        git(directory).args([
            "rev-parse",
            "--path-format=absolute",
            "--show-toplevel",
            "--git-common-dir",
        ]),
        "Could not locate Git worktree",
    )?;
    let mut locations = std::str::from_utf8(&locations)?.lines();
    let root = PathBuf::from(
        locations
            .next()
            .ok_or("Git did not report a worktree root.")?,
    );
    let common = PathBuf::from(
        locations
            .next()
            .ok_or("Git did not report its common directory.")?,
    );
    let path = checked_path(&root, asset)?;
    let mut input = tempfile::tempfile()?;
    writeln!(input, "{}", revision_spec(before, &path)?)?;
    writeln!(input, "{}", revision_spec(after, &path)?)?;
    input.rewind()?;
    let output = stdout(
        git(&root)
            .args(["cat-file", "--batch"])
            .stdin(Stdio::from(input)),
        "Could not read the Git revisions",
    )?;
    let mut output = Cursor::new(output);
    let first = read_blob(&mut output, before, &path)?;
    let second = read_blob(&mut output, after, &path)?;

    let first_pointer = LfsPointer::read(&first)?;
    let second_pointer = LfsPointer::read(&second)?;
    if first_pointer.is_none() && second_pointer.is_none() {
        return Ok((root.join(path), [first, second]));
    }
    let default_media = common.join("lfs/objects");
    let mut configured_media = None;
    let mut hydrate = |blob, pointer| match pointer {
        Some(pointer) => lfs_contents(
            &root,
            &default_media,
            &mut configured_media,
            &path,
            blob,
            pointer,
        ),
        None => Ok(blob),
    };
    let first = hydrate(first, first_pointer)?;
    let second = hydrate(second, second_pointer)?;
    Ok((root.join(path), [first, second]))
}
