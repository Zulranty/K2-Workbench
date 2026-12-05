use std::collections::BTreeMap;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};

use serde_json::{Value, json};

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

const OPERATIONS: &str =
    include_str!("../../Source/K2Workbench/Private/BlueprintPatchOperations.inl");

pub(super) struct Patch {
    pub rows: Value,
    pub revision: String,
}

pub(super) fn read(paths: &[PathBuf]) -> Result<Option<Patch>> {
    if paths.is_empty() {
        return Ok(None);
    }
    let operations: BTreeMap<_, _> = OPERATIONS
        .lines()
        .filter_map(|line| {
            let body = line.strip_prefix("PATCH_OP(")?.strip_suffix(')')?;
            let mut args = body.split(", ");
            Some((
                args.next()?.trim_matches('"'),
                (
                    args.next()?.parse::<usize>().ok()?,
                    args.next()?.parse::<usize>().ok()?,
                ),
            ))
        })
        .collect();
    let mut revision = String::new();
    let mut queue = Vec::new();
    for path in paths {
        let documents = if path == Path::new("-") {
            let text = io::read_to_string(io::stdin().lock())?;
            serde_json::Deserializer::from_str(text.trim_start_matches('\u{feff}'))
                .into_iter::<Value>()
                .collect::<std::result::Result<Vec<_>, _>>()?
        } else {
            let text = fs::read_to_string(path)
                .map_err(|error| format!("could not read patch {}: {error}", path.display()))?;
            vec![serde_json::from_str(text.trim_start_matches('\u{feff}'))?]
        };
        if documents.is_empty() {
            return Err("stdin needs at least one patch document".into());
        }
        let base_dir = path.parent().unwrap_or_else(|| Path::new(""));
        for document in documents {
            let mut rows = document;
            if let Some(envelope) = rows.as_object_mut() {
                let base = envelope
                    .remove("rev")
                    .or_else(|| envelope.remove("base"))
                    .ok_or("a patch envelope needs rev and patches")?;
                let base = base.as_str().ok_or("rev must be a hexadecimal string")?;
                if !matches!(base.len(), 16 | 64) || !base.bytes().all(|b| b.is_ascii_hexdigit()) {
                    return Err("rev must have 16 or 64 hexadecimal characters".into());
                }
                let base = base.to_ascii_lowercase();
                if !revision.is_empty() && revision != base {
                    return Err("all patch documents must use the same revision".into());
                }
                revision = base;
                let patches = envelope
                    .remove("patches")
                    .ok_or("a patch envelope needs patches")?;
                if !envelope.is_empty() {
                    return Err("unknown key in patch envelope".into());
                }
                rows = patches;
            }
            let Value::Array(rows) = rows else {
                return Err(
                    "--patch requires a non-empty array of [graph, operations] rows".into(),
                );
            };
            if rows.is_empty() {
                return Err(
                    "--patch requires a non-empty array of [graph, operations] rows".into(),
                );
            }
            for mut row in rows {
                prepare_row(&mut row, base_dir, &operations, queue.len() + 1)?;
                queue.push(row);
            }
        }
    }
    if revision.is_empty() && queue.iter().any(uses_short_address) {
        return Err("a patch using a short pin ID needs rev from the inspected graph".into());
    }
    Ok(Some(Patch {
        rows: Value::Array(queue),
        revision,
    }))
}

fn uses_short_address(row: &Value) -> bool {
    row[1].as_array().into_iter().flatten().any(|operation| {
        let Some(arguments) = operation.as_array() else {
            return false;
        };
        let count = match arguments[0].as_str() {
            Some("reset" | "=") => 1,
            Some("+" | "-") => 2,
            Some("insert" | "replace") => 4,
            _ => 0,
        };
        arguments.iter().skip(1).take(count).any(|argument| {
            argument
                .as_str()
                .is_some_and(|address| address.starts_with('@'))
        })
    })
}

fn prepare_row(
    row: &mut Value,
    base_dir: &Path,
    operations: &BTreeMap<&str, (usize, usize)>,
    number: usize,
) -> Result<()> {
    let columns = row
        .as_array_mut()
        .filter(|columns| {
            columns.len() == 2 && columns[0].as_str().is_some_and(|name| !name.is_empty())
        })
        .ok_or("expected a [graph, operations] row")?;
    let items = columns[1]
        .as_array_mut()
        .filter(|items| !items.is_empty())
        .ok_or("expected a non-empty operations array")?;
    for (index, item) in items.iter_mut().enumerate() {
        prepare_operation(item, base_dir, operations)
            .map_err(|error| format!("queue row {number}, operation {}: {error}", index + 1))?;
    }
    Ok(())
}

fn prepare_operation(
    item: &mut Value,
    base_dir: &Path,
    operations: &BTreeMap<&str, (usize, usize)>,
) -> Result<()> {
    let arguments = item.as_array_mut().ok_or("expected an operation array")?;
    if arguments.first().and_then(Value::as_str) == Some("paste-file") {
        if !(2..=3).contains(&arguments.len()) {
            return Err("paste-file needs a clipboard text path and optional aliases".into());
        }
        let name = arguments[1]
            .as_str()
            .ok_or("paste-file expects a string clipboard text path")?;
        let file = base_dir.join(name);
        let clipboard = fs::read_to_string(&file)
            .map_err(|error| format!("could not read {}: {error}", file.display()))?;
        arguments[0] = json!("paste");
        arguments[1] = json!(clipboard.trim_start_matches('\u{feff}'));
    }
    let verb = arguments
        .first()
        .and_then(Value::as_str)
        .ok_or("operation needs a verb")?;
    let &(minimum, maximum) = operations
        .get(verb)
        .ok_or_else(|| format!("unknown operation {verb}"))?;
    if !(minimum..=maximum).contains(&arguments.len()) {
        return Err(format!("wrong argument count for {verb}").into());
    }
    let strings = if verb == "=" && arguments.len() == 4 && arguments[3].is_object() {
        let neighbor = arguments[3].as_object().unwrap();
        let from = neighbor.get("from");
        let to = neighbor.get("to");
        let pin = neighbor.get("pin");
        if (from.is_none() && to.is_none())
            || (from.is_some() && to.is_some() && pin.is_some())
            || neighbor.len() != [from, to, pin].into_iter().flatten().count()
            || [from, to]
                .into_iter()
                .flatten()
                .any(|endpoint| !valid_neighbor(endpoint, pin))
        {
            return Err("provide from or to (or both), using an endpoint object for each pin when specifying both".into());
        }
        if !arguments[1]
            .as_str()
            .and_then(|address| address.get(..6))
            .is_some_and(|prefix| prefix.eq_ignore_ascii_case("title:"))
        {
            return Err("a neighbor selector requires title:Display Title.PinName".into());
        }
        &arguments[..3]
    } else if verb == "paste" && arguments.len() == 3 {
        if !(arguments[2].is_string()
            || arguments[2].as_object().is_some_and(|aliases| {
                !aliases.is_empty() && aliases.values().all(|id| id.is_string())
            }))
        {
            return Err(
                "paste expects an alias or a mapping of aliases to clipboard node IDs".into(),
            );
        }
        &arguments[..2]
    } else if verb == "replace-node" && arguments.len() == 4 {
        if !arguments[3].as_object().is_some_and(|pins| {
            pins.iter().all(|(from, to)| {
                !from.is_empty() && to.as_str().is_some_and(|to| !to.is_empty())
            })
        }) {
            return Err("replace-node expects a mapping of old pin names to new names".into());
        }
        &arguments[..3]
    } else {
        arguments.as_slice()
    };
    if !strings.iter().all(Value::is_string) {
        return Err(format!("{verb} arguments must be strings").into());
    }
    Ok(())
}

fn valid_neighbor(endpoint: &Value, legacy_pin: Option<&Value>) -> bool {
    let (node, pin) = if let Some(object) = endpoint.as_object() {
        let pin = object.get("pin");
        if legacy_pin.is_some() || object.len() != 1 + usize::from(pin.is_some()) {
            return false;
        }
        (object.get("node"), pin)
    } else {
        (Some(endpoint), legacy_pin)
    };
    node.and_then(Value::as_str)
        .is_some_and(|name| !name.trim().is_empty())
        && pin.is_none_or(|pin| {
            pin.as_str()
                .is_some_and(|name| !name.is_empty() && !name.eq_ignore_ascii_case("None"))
        })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn node_replacement_accepts_only_a_pin_name_mapping() {
        let arity = BTreeMap::from([("replace-node", (3, 4))]);
        let base = Path::new(".");
        for mut row in [
            json!(["replace-node", "old", "new"]),
            json!(["replace-node", "old", "new", {"then": "else"}]),
        ] {
            assert!(prepare_operation(&mut row, base, &arity).is_ok());
        }
        for mapping in [json!("then"), json!({"then": 1}), json!({"then": ""})] {
            let mut row = json!(["replace-node", "old", "new", mapping]);
            assert!(prepare_operation(&mut row, base, &arity).is_err());
        }
    }

    #[test]
    fn neighbor_selector_accepts_both_directions_and_preserves_old_value_syntax() {
        let arity = BTreeMap::from([("=", (3, 4))]);
        let base = Path::new(".");
        for selector in [
            json!({"from": "Event BeginPlay", "pin": "then"}),
            json!({"to": "K2Node_CallFunction_1"}),
            json!({"from": "Previous", "to": "Next"}),
            json!({"from": {"node": "Previous", "pin": "then"}, "to": {"node": "Next", "pin": "execute"}}),
            json!("Old value"),
        ] {
            let mut row = json!(["=", "title:Print String.InString", "New", selector]);
            assert!(prepare_operation(&mut row, base, &arity).is_ok());
        }
        for selector in [
            json!({"from": "Begin", "to": "End", "pin": "then"}),
            json!({"from": {"node": "Begin", "pin": "then"}, "pin": "then"}),
            json!({"from": {"pin": "then", "bad": true}}),
            json!({"from": "Begin", "pin": 2}),
            json!({"from": " "}),
        ] {
            let mut row = json!(["=", "title:Print String.InString", "New", selector]);
            assert!(prepare_operation(&mut row, base, &arity).is_err());
        }
        let mut row = json!(["=", "K2Node_CallFunction_0.InString", "New", {"from": "Begin"}]);
        assert!(prepare_operation(&mut row, base, &arity).is_err());
    }
}
