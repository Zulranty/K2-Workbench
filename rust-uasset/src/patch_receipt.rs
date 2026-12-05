use std::fs;
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use serde_json::{Value, json};

use crate::patch_verify;

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

pub(super) struct Receipt {
    pub id: String,
    pub dir: PathBuf,
}

impl Receipt {
    fn named(queue: &Path, id: &str) -> Result<Self> {
        if id.is_empty()
            || id.len() > 80
            || !id
                .bytes()
                .all(|c| c.is_ascii_alphanumeric() || matches!(c, b'_' | b'-'))
        {
            return Err(
                "request ID must contain 1–80 letters, digits, underscores or hyphens".into(),
            );
        }
        Ok(Self {
            id: id.into(),
            dir: queue.join("requests").join(format!("request-{id}")),
        })
    }

    pub fn existing(queue: &Path, id: &str) -> Result<Self> {
        let receipt = Self::named(queue, id)?;
        if !receipt.dir.is_dir() {
            return Err(format!("unknown request ID {id}").into());
        }
        Ok(receipt)
    }

    pub fn matches(&self, identity: &Value) -> Result<()> {
        if read(&self.dir.join("identity.json"))?.as_ref() != Some(identity) {
            return Err(format!(
                "request ID {} already belongs to a different patch",
                self.id
            )
            .into());
        }
        Ok(())
    }

    pub fn begin(queue: &Path, id: Option<&str>, identity: &Value) -> Result<(Self, bool)> {
        let root = queue.join("requests");
        fs::create_dir_all(&root)?;
        let receipt = if let Some(id) = id {
            let receipt = Self::named(queue, id)?;
            match fs::create_dir(&receipt.dir) {
                Ok(()) => receipt,
                Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {
                    receipt.matches(identity)?;
                    return Ok((receipt, false));
                }
                Err(error) => return Err(error.into()),
            }
        } else {
            let dir = tempfile::Builder::new()
                .prefix("request-")
                .tempdir_in(root)?
                .keep();
            let id = dir.file_name().unwrap().to_string_lossy()["request-".len()..].to_owned();
            Self { id, dir }
        };
        publish(&receipt.dir.join("identity.json"), identity)?;
        Ok((receipt, true))
    }

    pub fn status(&self, exclusive: bool) -> Result<Value> {
        if let Some(result) = read(&self.dir.join("result.json"))? {
            return Ok(result);
        }
        if exclusive {
            if let Some(response) = read(&self.dir.join("response.json"))? {
                if response["request_id"].as_str() != Some(&self.id) {
                    return Err("worker returned a mismatched request ID".into());
                }
                return self.finish(evaluate(response));
            }
            if let Some(request) = read(&self.dir.join("request.json"))? {
                let now = SystemTime::now().duration_since(UNIX_EPOCH)?.as_secs_f64();
                if request["deadline"]
                    .as_f64()
                    .is_some_and(|deadline| now >= deadline)
                    && worker_available(self.dir.parent().unwrap().parent().unwrap())?
                {
                    let mut status = self.unknown("The worker stopped without a final result. Inspect the affected packages before starting a new request.");
                    status["code"] = json!("result_unavailable");
                    return Ok(status);
                }
            }
        }
        Ok(self.unknown("No final result yet. Check the same request ID before retrying."))
    }

    pub fn unknown(&self, error: &str) -> Value {
        let contents = fs::read_to_string(self.dir.join("phase")).unwrap_or_default();
        let progress: Value = serde_json::from_str(&contents).unwrap_or_default();
        let phase = match progress["phase"].as_str().unwrap_or(contents.trim()) {
            "apply" => "apply",
            "save" => "save",
            _ => "dispatch",
        };
        let mut status = json!({"ok":false, "phase":phase, "state":"unknown", "code":"result_pending", "request_id":self.id, "error":error});
        add_save_progress(&mut status, &progress);
        status
    }

    pub fn finish(&self, mut result: Value) -> Result<Value> {
        if result["ok"] != true {
            result["request_id"] = json!(self.id);
        }
        publish(&self.dir.join("result.json"), &result)?;
        for file in [
            "request.json",
            "response.json",
            "compile_blueprints.py",
            "remote_compile.py",
            "phase",
        ] {
            let _ = fs::remove_file(self.dir.join(file));
        }
        Ok(result)
    }
}

pub(super) fn project_status(project: &Path, id: &str) -> Result<Value> {
    let root = project.parent().ok_or("expected a project file")?;
    let receipt = Receipt::existing(&root.join("Saved/K2WorkbenchAsset"), id)?;
    let lease = crate::compile::lock_project(root).ok();
    receipt.status(lease.is_some())
}

pub(super) fn project_worker_lock(queue: &Path) -> PathBuf {
    queue.join("worker.lock")
}

pub(super) fn worker_available(queue: &Path) -> Result<bool> {
    let file = fs::OpenOptions::new()
        .create(true)
        .truncate(false)
        .read(true)
        .write(true)
        .open(project_worker_lock(queue))?;
    match fs2::FileExt::try_lock_exclusive(&file) {
        Ok(()) => Ok(true),
        Err(error)
            if matches!(error.kind(), io::ErrorKind::WouldBlock)
                || error.raw_os_error() == fs2::lock_contended_error().raw_os_error() =>
        {
            Ok(false)
        }
        Err(error) => Err(error.into()),
    }
}

fn read(path: &Path) -> Result<Option<Value>> {
    match fs::read(path) {
        Ok(bytes) => Ok(Some(serde_json::from_slice(&bytes)?)),
        Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(None),
        Err(error) => Err(error.into()),
    }
}

fn publish(path: &Path, result: &Value) -> Result<()> {
    let mut temp = tempfile::NamedTempFile::new_in(path.parent().unwrap())?;
    serde_json::to_writer(&mut temp, result)?;
    temp.flush()?;
    temp.as_file().sync_all()?;
    temp.persist(path)?;
    Ok(())
}

fn evaluate(mut result: Value) -> Value {
    let verification = result.get_mut("saved_graphs").map(|graphs| {
        serde_json::from_value::<Vec<patch_verify::SavedPackage>>(graphs.take())
            .map_err(|error| format!("invalid graph snapshots: {error}"))
            .and_then(|packages| patch_verify::verify_packages(&packages))
    });
    if result["success"].as_bool() != Some(true) {
        let phase = result["phase"].as_str().unwrap_or("prepare");
        let code = match phase {
            "revision" => "revision_changed",
            "apply" => "patch_rejected",
            "intent" => "compiled_graph_changed",
            "compile" => "compilation_failed",
            "save" => "save_failed",
            "dispatch" => "worker_busy",
            "worker" => "worker_failed",
            _ => "preparation_failed",
        };
        let mut failure = json!({
            "ok": false, "phase": phase, "state": "none", "code": code,
            "error": result["error"].as_str().unwrap_or("Blueprint patch failed")
        });
        if let Some(failed) = result["failed"].as_str() {
            failure["failed"] = json!(failed);
        }
        for field in ["graph", "row", "operation", "verb"] {
            if let Some(value) = result.get(field) {
                failure[field] = value.clone();
            }
        }
        let assets = result["assets"].as_array().into_iter().flatten();
        let saved: Vec<_> = assets
            .clone()
            .filter(|asset| asset["saved"] == true)
            .filter_map(|asset| asset["path"].as_str())
            .collect();
        if !saved.is_empty() {
            failure["state"] = json!(if saved.len() == assets.clone().count() {
                "saved"
            } else {
                "partial"
            });
            failure["saved"] = json!(saved);
        } else if phase == "worker" {
            failure["state"] = json!("unknown");
            add_save_progress(&mut failure, &result["save_progress"]);
        }
        let diagnostics: Vec<_> = assets
            .filter(|asset| asset["success"] == false)
            .filter_map(|asset| asset["diagnostics"].as_array())
            .flatten()
            .filter_map(Value::as_str)
            .collect();
        if !diagnostics.is_empty() {
            failure["diagnostics"] = json!(diagnostics);
        }
        if let Some(Ok(packages)) = verification {
            failure["packages"] = json!(packages);
        }
        return failure;
    }
    let mut status = json!({"ok": true, "state": "verified", "assets": result["assets"]});
    if result["changed"] == false {
        status["changed"] = json!(false);
    }
    let verification =
        verification.unwrap_or_else(|| Err("Unreal returned no graph snapshots".into()));
    let error = match verification {
        Ok(packages) => {
            let failure = packages.iter().find_map(|package| match &package.outcome {
                patch_verify::VerificationOutcome::Failed { error } => Some(error.clone()),
                _ => None,
            });
            let superseded = packages.iter().any(|package| {
                matches!(
                    package.outcome,
                    patch_verify::VerificationOutcome::Superseded { .. }
                )
            });
            status["packages"] = json!(packages);
            if failure.is_none() && superseded {
                status["ok"] = json!(false);
                status["phase"] = json!("verify");
                status["state"] = json!("superseded");
                status["code"] = json!("saved_revision_superseded");
                status["error"] =
                    json!("A newer package revision replaced this operation's saved version.");
            }
            failure
        }
        Err(error) => Some(error),
    };
    if let Some(error) = error {
        status["ok"] = json!(false);
        status["phase"] = json!("verify");
        status["state"] = json!("saved");
        status["code"] = json!("verification_failed");
        status["error"] = json!(format!(
            "Could not verify the saved Blueprint data: {error}"
        ));
    }
    status
}

fn add_save_progress(status: &mut Value, progress: &Value) {
    if let Some(paths) = progress["saved"]
        .as_array()
        .filter(|paths| !paths.is_empty())
    {
        status["saved"] = json!(paths);
    }
    if let Some(current) = progress["current"].as_str() {
        status["current"] = json!(current);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn receipt_preserves_partial_saves_and_rejects_reuse_with_a_different_patch() {
        let queue = tempfile::tempdir().unwrap();
        let identity = json!({"patch":1});
        let (receipt, fresh) = Receipt::begin(queue.path(), Some("change"), &identity).unwrap();
        assert!(fresh);
        assert_eq!(receipt.status(true).unwrap()["state"], "unknown");
        publish(&receipt.dir.join("response.json"), &json!({
            "request_id":"change", "success":false, "phase":"save", "failed":"B", "error":"failed to save B",
            "assets":[{"path":"A","success":true,"saved":true},{"path":"B","success":true,"saved":false}],
        })).unwrap();
        let result = receipt.status(true).unwrap();
        assert_eq!(result["state"], "partial");
        assert_eq!(result["saved"], json!(["A"]));
        let (same, fresh) = Receipt::begin(queue.path(), Some("change"), &identity).unwrap();
        assert!(!fresh);
        assert_eq!(same.status(false).unwrap(), result);
        assert!(Receipt::begin(queue.path(), Some("change"), &json!({"patch":2})).is_err());
    }
}
