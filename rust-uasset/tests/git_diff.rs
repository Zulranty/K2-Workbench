use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use std::fs;
use std::path::Path;
use std::process::{Command, Output};

const WIDGET: &[u8] = include_bytes!("data/WBP_AnimTest.uasset");
const ASSET: &str = "Content/UI With Spaces/WBP_AnimTest.uasset";

fn git(root: &Path, args: &[&str]) -> String {
    let result = Command::new("git")
        .current_dir(root)
        .args(args)
        .output()
        .unwrap();
    assert!(
        result.status.success(),
        "git {args:?}: {}",
        String::from_utf8_lossy(&result.stderr)
    );
    String::from_utf8(result.stdout).unwrap().trim().into()
}

fn init(root: &Path) {
    git(root, &["init", "-b", "main"]);
    for (name, value) in [
        ("user.email", "test@example.invalid"),
        ("user.name", "K2 test"),
        ("commit.gpgsign", "false"),
    ] {
        git(root, &["config", "--local", name, value]);
    }
}

fn plain_commit(root: &Path) {
    fs::create_dir_all(root.join(ASSET).parent().unwrap()).unwrap();
    fs::write(root.join(ASSET), WIDGET).unwrap();
    git(root, &["-c", "filter.lfs.clean=", "add", "--", ASSET]);
    git(root, &["commit", "-m", "Blueprint as tracked blob"]);
    git(root, &["tag", "plain"]);
}

fn diff(root: &Path, before: &str, after: &str, graph: &str) -> Output {
    Command::new(env!("CARGO_BIN_EXE_uasset"))
        .args(["diff", "--git"])
        .arg(root)
        .args([ASSET, before, after, graph])
        .env("K2_UASSET_CACHE_DIR", root.join(".git").join("k2-cache"))
        .env("GIT_LFS_SKIP_SMUDGE", "1")
        .output()
        .unwrap()
}

fn assert_unchanged(output: Output) {
    assert!(
        output.status.success(),
        "{}",
        String::from_utf8_lossy(&output.stderr)
    );
    let reply: Value = serde_json::from_slice(&output.stdout).unwrap();
    assert_eq!(reply, json!({"compared": 1, "changes": []}));
}

#[test]
fn diff_reads_committed_blobs_even_when_the_asset_and_its_directory_are_missing() {
    let fixture = tempfile::tempdir().unwrap();
    let root = fixture.path();
    init(root);
    plain_commit(root);
    git(root, &["commit", "--allow-empty", "-m", "Second revision"]);
    let asset = root.join(ASSET);
    fs::remove_file(&asset).unwrap();
    fs::remove_dir(asset.parent().unwrap()).unwrap();
    let index = fs::read(root.join(".git/index")).unwrap();
    assert_unchanged(diff(root, "HEAD~1", "main", "EventGraph"));
    let graph_error = diff(root, "plain", "HEAD", "MissingGraph");
    assert!(!graph_error.status.success());
    assert!(String::from_utf8_lossy(&graph_error.stderr).contains("Graph not found: MissingGraph"));
    let ref_error = diff(root, "missing-revision", "HEAD", "EventGraph");
    assert!(!ref_error.status.success());
    assert!(String::from_utf8_lossy(&ref_error.stderr).contains("missing-revision"));
    assert_eq!(fs::read(root.join(".git/index")).unwrap(), index);
    assert_eq!(git(root, &["branch", "--show-current"]), "main");
    assert!(!asset.exists());
}

#[test]
fn diff_uses_custom_lfs_storage_and_can_fetch_a_missing_object_without_checkout() {
    if !Command::new("git")
        .args(["lfs", "version"])
        .output()
        .is_ok_and(|output| output.status.success())
    {
        eprintln!("Git LFS is required for the LFS integration fixture.");
        return;
    }
    let fixture = tempfile::tempdir().unwrap();
    let remote = tempfile::tempdir().unwrap();
    let root = fixture.path();
    init(root);
    plain_commit(root);
    git(remote.path(), &["init", "--bare", "-b", "main"]);
    git(
        root,
        &["remote", "add", "origin", remote.path().to_str().unwrap()],
    );
    // Install only the fixture's filters, keeping hooks and all configuration local.
    git(root, &["lfs", "install", "--local", "--skip-repo"]);
    git(root, &["config", "--local", "lfs.storage", "k2-lfs"]);
    git(root, &["lfs", "track", "*.uasset"]);
    git(root, &["add", "--renormalize", "--", ASSET]);
    git(root, &["add", ".gitattributes"]);
    git(root, &["commit", "-m", "Blueprint stored in LFS"]);
    let oid = format!("{:x}", Sha256::digest(WIDGET));
    let pointer = git(root, &["show", &format!("HEAD:{ASSET}")]);
    assert!(pointer.contains(&format!("oid sha256:{oid}")));
    git(root, &["lfs", "push", "origin", "main"]);
    let media = git(root, &["lfs", "env"])
        .lines()
        .find_map(|line| line.strip_prefix("LocalMediaDir="))
        .unwrap()
        .to_owned();
    let cached = Path::new(&media)
        .join(&oid[..2])
        .join(&oid[2..4])
        .join(&oid);
    let index = fs::read(root.join(".git/index")).unwrap();
    fs::write(root.join(ASSET), b"local change that is not a Blueprint").unwrap();
    assert_unchanged(diff(root, "plain", "HEAD", "EventGraph"));
    fs::rename(&cached, cached.with_extension("away")).unwrap();
    assert_unchanged(diff(root, "plain", "HEAD", "EventGraph"));
    assert_eq!(fs::read(&cached).unwrap(), WIDGET);

    fs::write(&cached, vec![0; WIDGET.len()]).unwrap();
    let corrupt = diff(root, "plain", "HEAD", "EventGraph");
    assert!(!corrupt.status.success());
    assert!(String::from_utf8_lossy(&corrupt.stderr).contains("SHA-256 verification"));
    assert_eq!(fs::read(root.join(".git/index")).unwrap(), index);
    assert_eq!(git(root, &["branch", "--show-current"]), "main");
    assert_eq!(
        fs::read(root.join(ASSET)).unwrap(),
        b"local change that is not a Blueprint"
    );
}
