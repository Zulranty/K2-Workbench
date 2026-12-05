use std::fs;
use std::io::{self, Write};
use std::path::Path;

use serde_json::{Value, json};

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

pub const SECTION: &str = "/Script/PythonScriptPlugin.PythonScriptPluginSettings";
const SETTINGS: &[(&str, &str)] = &[
    ("bRemoteExecution", "True"),
    ("RemoteExecutionMulticastBindAddress", "127.0.0.1"),
    ("RemoteExecutionMulticastTtl", "0"),
    ("RemoteExecutionMulticastGroupEndpoint", "239.0.0.1:6766"),
];

fn edited_ini(source: &str) -> String {
    let newline = if source.contains("\r\n") {
        "\r\n"
    } else {
        "\n"
    };
    let mut output = String::new();
    let mut inside = false;
    let mut found = false;
    let mut keys = [false; SETTINGS.len()];

    for line in source.split_inclusive('\n') {
        let trimmed = line.trim().trim_start_matches('\u{feff}');
        if trimmed.starts_with('[') && trimmed.ends_with(']') {
            if inside {
                append_missing(&mut output, &keys, newline);
            }
            inside = trimmed[1..trimmed.len() - 1].eq_ignore_ascii_case(SECTION);
            if inside {
                found = true;
                keys.fill(false);
            }
        }
        let setting = if inside {
            trimmed.split_once('=').and_then(|(key, value)| {
                let key = key.trim().trim_start_matches(['+', '.', '-', '!']);
                SETTINGS
                    .iter()
                    .position(|(name, _)| key.eq_ignore_ascii_case(name))
                    .map(|index| (index, value.trim()))
            })
        } else {
            None
        };
        if let Some((index, previous)) = setting {
            let (name, value) = SETTINGS[index];
            if previous == value && !trimmed.starts_with(['+', '.', '-', '!']) {
                output.push_str(line);
            } else {
                output.push_str(&format!("{name}={value}{newline}"));
            }
            keys[index] = true;
        } else {
            output.push_str(line);
        }
    }

    if !found {
        end_line(&mut output, newline);
        if !output.is_empty() {
            output.push_str(newline);
        }
        output.push_str(&format!("[{SECTION}]{newline}"));
    }
    if inside || !found {
        append_missing(&mut output, &keys, newline);
    }
    output
}

fn end_line(output: &mut String, newline: &str) {
    if !output.is_empty() && !output.ends_with('\n') {
        output.push_str(newline);
    }
}

fn append_missing(output: &mut String, seen: &[bool], newline: &str) {
    for ((name, value), present) in SETTINGS.iter().zip(seen) {
        if !present {
            end_line(output, newline);
            output.push_str(&format!("{name}={value}{newline}"));
        }
    }
}

fn read_ini(path: &Path) -> Result<(String, bool)> {
    let data = match fs::read(path) {
        Ok(data) => data,
        Err(error) if error.kind() == io::ErrorKind::NotFound => Vec::new(),
        Err(error) => return Err(error.into()),
    };
    if let Some(data) = data.strip_prefix(&[0xff, 0xfe]) {
        if data.len() % 2 != 0 {
            return Err("invalid UTF-16LE Unreal config".into());
        }
        let text = String::from_utf16(
            &data
                .chunks_exact(2)
                .map(|bytes| u16::from_le_bytes([bytes[0], bytes[1]]))
                .collect::<Vec<_>>(),
        )?;
        Ok((text, true))
    } else {
        Ok((String::from_utf8(data)?, false))
    }
}

fn publish(path: &Path, data: &[u8]) -> Result<()> {
    let root = path.parent().ok_or("config file must have a parent")?;
    fs::create_dir_all(root)?;
    let mut candidate = tempfile::NamedTempFile::new_in(root)?;
    candidate.write_all(data)?;
    candidate.as_file().sync_all()?;
    candidate.persist(path)?;
    Ok(())
}

pub fn configure(project: &Path) -> Result<bool> {
    let descriptor = fs::read_to_string(project)?;
    let mut data: Value = serde_json::from_str(descriptor.trim_start_matches('\u{feff}'))?;
    let document = data
        .as_object_mut()
        .ok_or(".uproject must contain a JSON object")?;
    let plugins = document
        .entry("Plugins")
        .or_insert_with(|| json!([]))
        .as_array_mut()
        .ok_or(".uproject Plugins must be an array")?;
    let missing = !plugins.iter().any(|entry| {
        entry["Name"]
            .as_str()
            .is_some_and(|name| name.eq_ignore_ascii_case("PythonScriptPlugin"))
    });
    if missing {
        plugins.push(json!({"Name": "PythonScriptPlugin", "Enabled": true}));
    }
    let mut descriptor_changed = missing;
    for entry in plugins {
        if entry["Name"]
            .as_str()
            .is_some_and(|name| name.eq_ignore_ascii_case("PythonScriptPlugin"))
            && entry["Enabled"].as_bool() != Some(true)
        {
            entry["Enabled"] = json!(true);
            descriptor_changed = true;
        }
    }

    let ini = project.parent().unwrap().join("Config/UserEngine.ini");
    let (original, utf16) = read_ini(&ini)?;
    let updated = edited_ini(&original);
    let ini_changed = original != updated;
    if ini_changed {
        let bytes = if utf16 {
            [0xff, 0xfe]
                .into_iter()
                .chain(updated.encode_utf16().flat_map(u16::to_le_bytes))
                .collect()
        } else {
            updated.into_bytes()
        };
        publish(&ini, &bytes)?;
    }
    if descriptor_changed {
        let mut bytes = if descriptor.starts_with('\u{feff}') {
            vec![0xef, 0xbb, 0xbf]
        } else {
            Vec::new()
        };
        let newline = if descriptor.contains("\r\n") {
            "\r\n"
        } else {
            "\n"
        };
        bytes.extend(
            serde_json::to_string_pretty(&data)?
                .replace('\n', newline)
                .as_bytes(),
        );
        bytes.extend(newline.as_bytes());
        publish(project, &bytes)?;
    }
    Ok(descriptor_changed || ini_changed)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn config_is_local_idempotent_and_preserves_other_settings() {
        let directory = tempfile::tempdir().unwrap();
        let project = directory.path().join("Test.uproject");
        let config = directory.path().join("Config");
        fs::create_dir_all(&config).unwrap();
        let engine_file = config.join("DefaultEngine.ini");
        fs::write(&engine_file, "[Existing]\nValue=Keep\n").unwrap();
        fs::write(&project, r#"{"FileVersion":3,"Plugins":[{"Name":"Other","Enabled":true},{"Name":"PythonScriptPlugin","Enabled":false,"Optional":true}]}"#).unwrap();
        let ini_file = config.join("UserEngine.ini");
        fs::write(&ini_file, format!("; Comment\r\n[Existing]\r\nValue=Keep\r\n[{SECTION}]\r\nbRemoteExecution=False\r\nBuffer=200\r\n[End]\r\nLast=1\r\n")).unwrap();

        assert!(configure(&project).unwrap());
        assert!(!configure(&project).unwrap());
        let ini = fs::read_to_string(ini_file).unwrap();
        assert!(ini.contains("; Comment\r\n[Existing]\r\nValue=Keep\r\n"));
        assert!(ini.contains("\r\nbRemoteExecution=True\r\nBuffer=200\r\n"));
        assert!(ini.contains("\r\nRemoteExecutionMulticastBindAddress=127.0.0.1\r\n"));
        assert!(ini.contains("\r\nRemoteExecutionMulticastTtl=0\r\n"));
        assert!(ini.ends_with("[End]\r\nLast=1\r\n"));
        assert_eq!(
            fs::read_to_string(engine_file).unwrap(),
            "[Existing]\nValue=Keep\n"
        );
        let descriptor: Value = serde_json::from_slice(&fs::read(&project).unwrap()).unwrap();
        assert_eq!(
            descriptor["Plugins"][0],
            json!({"Name":"Other","Enabled":true})
        );
        assert_eq!(
            descriptor["Plugins"][1],
            json!({"Name":"PythonScriptPlugin","Enabled":true,"Optional":true})
        );
    }
}
