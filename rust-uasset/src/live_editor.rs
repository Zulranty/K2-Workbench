use std::fs::{self, File, OpenOptions};
use std::io::{self, Write};
use std::path::Path;

use serde::Deserialize;

const PROTOCOL: u32 = 1;
const MAX_SESSION: usize = 96;

pub(super) struct Connection {
    pipe: File,
    pub pid: u32,
}

#[derive(Deserialize)]
struct Endpoint {
    protocol: u32,
    pid: u32,
    project: String,
    pipe: String,
}

impl Endpoint {
    fn matches(&self, project: &Path) -> bool {
        let prefix = format!(r"\\.\pipe\k2-workbench-asset-{}-", self.pid);
        self.protocol == PROTOCOL
            && self.pid != 0
            && super::compile::same_path(Path::new(&self.project), project)
            && self.pipe.strip_prefix(&prefix).is_some_and(|nonce| {
                nonce.len() == 32 && nonce.bytes().all(|byte| byte.is_ascii_hexdigit())
            })
    }
}

pub(super) fn connect(queue: &Path, project: &Path) -> io::Result<Option<Connection>> {
    if !cfg!(windows) {
        return Ok(None);
    }
    let files = match fs::read_dir(queue.join("live")) {
        Ok(files) => files,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(error) => return Err(error),
    };
    let mut found = None;
    for file in files {
        let path = file?.path();
        if path.extension().and_then(|ext| ext.to_str()) != Some("json") {
            continue;
        }
        let bytes = match fs::read(&path) {
            Ok(bytes) => bytes,
            Err(error) if error.kind() == io::ErrorKind::NotFound => continue,
            Err(error) => return Err(error),
        };
        let Ok(endpoint) = serde_json::from_slice::<Endpoint>(&bytes) else {
            continue;
        };
        if !endpoint.matches(project) {
            continue;
        }
        let pipe = match OpenOptions::new().write(true).open(&endpoint.pipe) {
            Ok(pipe) => pipe,
            Err(error) if error.kind() == io::ErrorKind::NotFound => continue,
            Err(error) if error.raw_os_error() == Some(231) => {
                return Err(io::Error::new(
                    io::ErrorKind::WouldBlock,
                    "the Unreal editor pipe is busy",
                ));
            }
            Err(error) => return Err(error),
        };
        if found.is_some() {
            return Err(io::Error::other(
                "more than one live K2 Workbench editor uses this project",
            ));
        }
        found = Some(Connection {
            pipe,
            pid: endpoint.pid,
        });
    }
    Ok(found)
}

impl Connection {
    pub(super) fn submit(mut self, session: &str) -> io::Result<()> {
        if !session_id(session) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "invalid Unreal session ID",
            ));
        }
        // The server reads one bounded message. A successful write means Unreal can accept the job
        // after this handle closes, so callers must never retry it through another transport.
        let written = self.pipe.write(session.as_bytes())?;
        if written != session.len() {
            return Err(io::Error::new(
                io::ErrorKind::WriteZero,
                "incomplete Unreal pipe message",
            ));
        }
        Ok(())
    }
}

fn session_id(id: &str) -> bool {
    id.len() <= MAX_SESSION
        && id
            .strip_prefix("request-")
            .or_else(|| id.strip_prefix("compile-"))
            .is_some_and(|tail| {
                !tail.is_empty()
                    && tail
                        .bytes()
                        .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'-'))
            })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_the_matching_project_and_bound_pipe_are_eligible() {
        let mut endpoint = Endpoint {
            protocol: PROTOCOL,
            pid: 821,
            project: "E:/Work/Fixture/Example.uproject".into(),
            pipe: format!(r"\\.\pipe\k2-workbench-asset-821-{}", "A".repeat(32)),
        };
        assert!(endpoint.matches(Path::new(r"E:\Work\Fixture\Example.uproject")));
        assert!(!endpoint.matches(Path::new("E:/Other/Fixture/Example.uproject")));
        endpoint.pid = 822;
        assert!(!endpoint.matches(Path::new("E:/Work/Fixture/Example.uproject")));
        assert!(session_id("request-my-edit_2"));
        assert!(session_id("compile-nAMz2"));
        assert!(!session_id("request-../outside"));
        assert!(!session_id("C:/tmp/file"));
    }
}
