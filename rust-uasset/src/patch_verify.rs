use std::path::PathBuf;
use std::{
    collections::{BTreeMap, BTreeSet},
    fs,
};

use rust_uasset::{graph::Pin, guess_package_path, object, package::Package, property::{StructValue, Value}};
use serde::{Deserialize, Serialize};

#[derive(Deserialize)]
pub(crate) struct SavedPackage {
    file: PathBuf,
    package: String,
    graphs: Vec<Graph>,
    saved_revision: Option<String>,
    #[serde(default)]
    metadata: Vec<SavedMetadata>,
}

#[derive(Serialize)]
pub(crate) struct PackageVerification {
    package: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    revision: Option<String>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    changes: Vec<GraphChanges>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    metadata: Vec<SavedMetadata>,
    #[serde(flatten)]
    pub(crate) outcome: VerificationOutcome,
}

#[derive(Clone, Deserialize, Serialize)]
struct SavedMetadata {
    kind: String,
    target: String,
    field: String,
    value: String,
}

#[derive(Serialize)]
#[serde(tag = "state", rename_all = "snake_case")]
pub(crate) enum VerificationOutcome {
    Verified,
    Superseded { current_revision: String },
    Failed { error: String },
}

#[derive(Deserialize)]
struct Graph {
    path: String,
    nodes: Vec<Node>,
    #[serde(default)]
    pins_only: bool,
    node_changes: Option<NodeChanges>,
}

#[derive(Clone, Copy, Deserialize, Serialize)]
struct NodeChanges {
    added: usize,
    removed: usize,
}

#[derive(Serialize)]
struct GraphChanges {
    graph: String,
    nodes: usize,
    #[serde(flatten)]
    changes: NodeChanges,
}

#[derive(Deserialize)]
struct Node {
    name: String,
    class: String,
    id: Option<String>,
    x: Option<i64>,
    y: Option<i64>,
    pins: Vec<SavedPin>,
    #[serde(default)]
    members: BTreeMap<String, SavedMember>,
    local_variables: Option<Vec<SavedLocal>>,
}

#[derive(Deserialize)]
struct SavedMember {
    name: String,
    class: String,
    #[serde(rename = "self")]
    self_context: bool,
    scope: Option<String>,
    local_id: Option<String>,
}

#[derive(Deserialize)]
struct SavedLocal {
    id: String,
    name: String,
    default_value: String,
    category: String,
    subcategory: String,
    type_object: String,
    container: u8,
    #[serde(rename = "ref")]
    reference: bool,
    #[serde(rename = "const")]
    constant: bool,
    weak: bool,
    map_value: Option<SavedTerminal>,
}

#[derive(Deserialize)]
struct SavedTerminal {
    category: String,
    subcategory: String,
    type_object: String,
}

#[derive(Deserialize)]
struct SavedPin {
    id: String,
    name: String,
    direction: u8,
    category: String,
    subcategory: String,
    type_object: String,
    container: u8,
    #[serde(rename = "ref")]
    reference: Option<bool>,
    #[serde(rename = "const")]
    constant: Option<bool>,
    weak: Option<bool>,
    map_value: Option<SavedTerminal>,
    default_value: String,
    default_object: String,
    default_text: Option<String>,
    links: Vec<Link>,
}

#[derive(Deserialize)]
struct Link {
    node: String,
    pin: String,
}

pub(crate) fn verify_json(reader: impl std::io::Read) -> Result<(), String> {
    let packages: Vec<SavedPackage> = serde_json::from_reader(reader)
        .map_err(|error| format!("invalid graph snapshots: {error}"))?;
    verify(&packages)
}

pub(crate) fn verify(packages: &[SavedPackage]) -> Result<(), String> {
    for package in verify_packages(packages)? {
        match package.outcome {
            VerificationOutcome::Verified => {}
            VerificationOutcome::Superseded { current_revision } => {
                return Err(format!(
                    "{}: saved revision was superseded by {}",
                    package.package, current_revision
                ));
            }
            VerificationOutcome::Failed { error } => return Err(error),
        }
    }
    Ok(())
}

pub(crate) fn verify_packages(
    packages: &[SavedPackage],
) -> Result<Vec<PackageVerification>, String> {
    if packages.is_empty() {
        return Err("Unreal returned no graph snapshots; update K2 Workbench".into());
    }
    Ok(packages
        .iter()
        .map(|expected| {
            let outcome = match verify_package(expected) {
                Ok(Some(current_revision)) => VerificationOutcome::Superseded { current_revision },
                Ok(None) => VerificationOutcome::Verified,
                Err(error) => VerificationOutcome::Failed { error },
            };
            let changes = if matches!(outcome, VerificationOutcome::Verified) {
                expected.graphs.iter().filter_map(|graph| {
                    let delta = graph.node_changes.as_ref()?;
                    Some(GraphChanges {
                        graph: graph.path.clone(),
                        nodes: graph.nodes.len(),
                        changes: *delta,
                    })
                }).collect()
            } else {
                Vec::new()
            };
            PackageVerification {
                package: expected.package.clone(),
                revision: expected.saved_revision.clone(),
                changes,
                metadata: if matches!(outcome, VerificationOutcome::Verified) {
                    expected.metadata.clone()
                } else {
                    Vec::new()
                },
                outcome,
            }
        })
        .collect())
}

fn verify_package(expected: &SavedPackage) -> Result<Option<String>, String> {
    let data = fs::read(&expected.file)
        .map_err(|error| format!("{}: {error}", expected.file.display()))?;
    if let Some(revision) = &expected.saved_revision {
        let actual = blake3::hash(&data).to_hex().to_string();
        if &actual != revision {
            return Ok(Some(actual));
        }
    }
    let mut package = Package::from_bytes(data)
        .map_err(|error| format!("{}: {error}", expected.file.display()))?;
    if package.package_path().is_empty() {
        package.path_hint = guess_package_path(&expected.file);
    }
    verify_metadata(&package, expected)?;
    if expected.graphs.is_empty() {
        return Err(format!(
            "{}: no affected graphs were recorded",
            expected.package
        ));
    }
    let graph_names: BTreeSet<_> = expected
        .graphs
        .iter()
        .filter_map(|graph| graph.path.rsplit(['.', ':']).next())
        .collect();
    let paths: BTreeMap<_, _> = package
        .exports
        .iter()
        .enumerate()
        .filter(|(_, export)| graph_names.contains(export.object_name.as_str()))
        .map(|(index, _)| (package.export_rel_path(index as i32 + 1), index))
        .collect();

    for graph in &expected.graphs {
        let context = format!("{}.{}", expected.package, graph.path);
        if graph.pins_only && graph.nodes.is_empty() {
            return Err(format!("{context}: no edited pins were recorded"));
        }
        if graph.node_changes.as_ref().is_some_and(|delta| graph.pins_only || delta.added > graph.nodes.len()) {
            return Err(format!("{context}: invalid node changes in the full graph snapshot"));
        }
        let graph_index = paths
            .get(&graph.path)
            .ok_or_else(|| format!("{context}: graph is missing"))?;
        let object = object::read_object(&package, *graph_index);
        let members = match object.prop("Nodes") {
            Some(Value::Array(members)) => members.as_slice(),
            None if graph.nodes.is_empty() && object.errors.is_empty() => &[],
            _ => return Err(format!("{context}: could not read the node list")),
        };
        let mut nodes = BTreeMap::new();
        for member in members {
            let Value::Object(index) = member else {
                return Err(format!("{context}: invalid node reference"));
            };
            if *index == 0 {
                continue;
            }
            let export = package
                .export(*index)
                .filter(|_| *index > 0)
                .ok_or_else(|| format!("{context}: missing node export {index}"))?;
            if nodes
                .insert(export.object_name.as_str(), (*index - 1) as usize)
                .is_some()
            {
                return Err(format!("{context}: duplicate node name in the saved graph"));
            }
        }
        if !graph.pins_only && nodes.len() != graph.nodes.len() {
            return Err(format!(
                "{context}: expected {} nodes, found {}",
                graph.nodes.len(),
                nodes.len()
            ));
        }
        for node in &graph.nodes {
            let context = format!("{context}.{}", node.name);
            let index = nodes
                .get(node.name.as_str())
                .ok_or_else(|| format!("{context}: node is missing"))?;
            let actual = object::read_object(&package, *index);
            if !actual.errors.is_empty() {
                return Err(format!("{context}: could not decode the saved node: {}", actual.errors.join(", ")));
            }
            let export = &package.exports[*index];
            if object_path(&package, &expected.package, export.class_index) != node.class {
                return Err(format!("{context}: node class differs"));
            }
            if let Some(id) = &node.id {
                if !matches!(actual.prop("NodeGuid"), Some(Value::Guid(guid)) if guid.to_string() == *id)
                {
                    return Err(format!("{context}: node ID differs"));
                }
            }
            if [("NodePosX", node.x), ("NodePosY", node.y)].into_iter().any(|(axis, value)| {
                value.is_some_and(|value| actual.prop(axis).and_then(Value::as_i64).unwrap_or(0) != value)
            }) {
                return Err(format!("{context}: node position differs"));
            }
            for (field, expected_member) in &node.members {
                let member = actual.prop(field).and_then(Value::as_struct);
                let name = member
                    .and_then(|data| data.get("MemberName"))
                    .and_then(Value::as_str)
                    .unwrap_or("None");
                let parent = member
                    .and_then(|data| data.get("MemberParent"))
                    .and_then(Value::as_object)
                    .unwrap_or(0);
                let is_self = matches!(
                    member.and_then(|data| data.get("bSelfContext")),
                    Some(Value::Bool(true))
                );
                if name != expected_member.name
                    || object_path(&package, &expected.package, parent) != expected_member.class
                    || is_self != expected_member.self_context
                    || expected_member.scope.as_deref().is_some_and(|scope| {
                        member.and_then(|data| data.get("MemberScope")).and_then(Value::as_str)
                            != Some(scope)
                    })
                    || expected_member.local_id.as_ref().is_some_and(|id| {
                        !matches!(member.and_then(|data| data.get("MemberGuid")), Some(Value::Guid(guid)) if guid.to_string() == *id)
                    })
                {
                    return Err(format!(
                        "{context}: {field} differs (expected {})",
                        expected_member.name
                    ));
                }
            }
            if let Some(locals) = &node.local_variables {
                verify_locals(&package, &expected.package, &context, locals, actual.prop("LocalVariables"))?;
            }
            if graph.pins_only {
                if node.pins.is_empty() {
                    return Err(format!("{context}: no edited pins were recorded"));
                }
                for saved in &node.pins {
                    let pin = actual
                        .pins()
                        .iter()
                        .find(|pin| pin.id.to_string() == saved.id)
                        .ok_or_else(|| format!("{context}.{}: pin is missing", saved.name))?;
                    if let Some(difference) =
                        pin_difference(&package, &expected.package, saved, pin)
                    {
                        return Err(format!("{context}.{}: {difference}", saved.name));
                    }
                }
                continue;
            }
            if actual.pins().len() != node.pins.len() {
                return Err(format!(
                    "{context}: expected {} pins, read {}",
                    node.pins.len(),
                    actual.pins().len()
                ));
            }
            for (saved, pin) in node.pins.iter().zip(actual.pins()) {
                if let Some(difference) = pin_difference(&package, &expected.package, saved, pin) {
                    return Err(format!("{context}.{}: {difference}", saved.name));
                }
            }
        }
    }
    Ok(None)
}

fn metadata_text(value: Option<&Value>) -> Option<String> {
    match value? {
        Value::Text(value) => Some(value.display()),
        value => value.as_str().map(str::to_owned),
    }
}

// Decode the member declaration independently of the editor. Presence-only tags may have
// an empty DataValue, while boolean metadata must contain a true value.
fn variable_detail(variable: &StructValue, field: &str) -> Option<String> {
    let flags = || variable.get("PropertyFlags")?.as_i64().map(|value| value as u64);
    let flag = |mask| Some((flags()? & mask != 0).to_string());
    let key = match field {
        "category" => return metadata_text(variable.get("Category")),
        "instanceEditable" => return Some((flags()? & 0x10001 == 1).to_string()),
        "blueprintReadOnly" => return flag(0x10),
        "transient" => return flag(0x2000),
        "config" => return flag(0x4000),
        "saveGame" => return flag(0x0100_0000),
        "deprecated" => return flag(0x2000_0000),
        "exposeToCinematics" => return flag(0x0002_0000_0000),
        "advancedDisplay" => return flag(0x0400_0000_0000),
        "replication" => {
            let handler = variable.get("RepNotifyFunc").and_then(Value::as_str)
                .is_some_and(|s| !s.is_empty() && s != "None");
            return match (flags()? & 0x0001_0000_0020, handler) {
                (0, false) => Some("none".into()),
                (0x20, false) => Some("replicated".into()),
                (0x0001_0000_0020, true) => Some("repnotify".into()),
                _ => None,
            };
        }
        "replicationCondition" => return match variable.get("ReplicationCondition") {
            None => Some("COND_None".into()),
            Some(value) => value.as_str().map(str::to_owned),
        },
        "access" => "BlueprintPrivate",
        "description" => "Tooltip",
        "show3DWidget" => "MakeEditWidget",
        "units" => "ForceUnits",
        "fieldNotifyTargets" => "FieldNotify",
        "exposeOnSpawn" | "multiLine" | "bitmask" | "bitmaskEnum" | "getOptions"
        | "deprecationMessage" | "fieldNotify" | "uiMin" | "uiMax" | "clampMin" | "clampMax" => field,
        _ => return None,
    };
    let item = match variable.get("MetaDataArray") {
        Some(Value::Array(items)) => items.iter().filter_map(Value::as_struct)
            .find(|item| item.get("DataKey").and_then(Value::as_str)
                .is_some_and(|name| name.eq_ignore_ascii_case(key))),
        None => None,
        _ => return None,
    };
    let value = match item.and_then(|item| item.get("DataValue")) {
        Some(value) => value.as_str()?,
        None => "",
    };
    let enabled = value.eq_ignore_ascii_case("true") || value == "1";
    Some(match field {
        "access" => if enabled { "private" } else { "public" }.into(),
        "bitmask" | "fieldNotify" => item.is_some().to_string(),
        "exposeOnSpawn" | "show3DWidget" | "multiLine" => enabled.to_string(),
        _ => value.to_owned(),
    })
}

fn verify_metadata(package: &Package, expected: &SavedPackage) -> Result<(), String> {
    let export = |path: &str| {
        let name = path.rsplit(['.', ':']).next().unwrap_or_default();
        package.exports.iter().enumerate().find_map(|(index, export)| {
            (export.object_name == name && package.export_rel_path(index as i32 + 1) == path)
                .then_some(index)
        })
    };
    let asset_name = expected.package.rsplit('/').next().unwrap_or_default();
    let mut blueprint = None;
    for edit in &expected.metadata {
        let context = format!("{} {} {}", expected.package, edit.kind, edit.target);
        let missing = || format!("{context}: cannot read saved {}", edit.field);
        let actual = match (edit.kind.as_str(), edit.field.as_str()) {
            ("function", "category" | "access" | "description") => {
                let graph = object::read_object(package, export(edit.target.as_str()).ok_or_else(missing)?);
                let Some(Value::Array(nodes)) = graph.prop("Nodes") else {
                    return Err(missing());
                };
                let mut entries = nodes
                    .iter()
                    .filter_map(Value::as_object)
                    .filter(|&node| node > 0 && package.class_name(node) == "K2Node_FunctionEntry");
                let entry_index = entries.next().ok_or_else(missing)?;
                if entries.next().is_some() {
                    return Err(missing());
                }
                let entry = object::read_object(package, (entry_index - 1) as usize);
                if edit.field == "access" {
                    match entry.prop("ExtraFlags").and_then(Value::as_i64).unwrap_or_default() & 0x000e0000 {
                        0x00020000 => Some("public".into()),
                        0x00040000 => Some("private".into()),
                        0x00080000 => Some("protected".into()),
                        _ => None,
                    }
                } else {
                    let metadata = match entry.prop("MetaData") {
                        Some(value) => Some(value.as_struct().ok_or_else(missing)?),
                        None => None,
                    };
                    if edit.field == "description" {
                        match metadata.and_then(|value| value.get("ToolTip")) {
                            Some(value) => metadata_text(Some(value)),
                            None => Some(String::new()),
                        }
                    } else {
                        metadata_text(metadata.and_then(|value| value.get("Category")))
                    }
                }
            }
            ("variable", field) => {
                let blueprint = match &mut blueprint {
                    Some(blueprint) => blueprint,
                    slot @ None => slot.insert(object::read_object(package, export(asset_name).ok_or_else(missing)?)),
                };
                let Some(Value::Array(variables)) = blueprint.prop("NewVariables") else {
                    return Err(missing());
                };
                let variable = variables.iter().filter_map(Value::as_struct)
                    .find(|var| var.get("VarName").and_then(Value::as_str) == Some(edit.target.as_str()))
                    .ok_or_else(missing)?;
                variable_detail(variable, field)
            }
            _ => return Err(format!("{context}: unknown metadata field {}", edit.field)),
        };
        if actual.as_deref() != Some(edit.value.as_str()) {
            return Err(format!(
                "{context}: {} differs (expected {:?}, read {actual:?})",
                edit.field, edit.value
            ));
        }
    }
    Ok(())
}

fn verify_locals(
    package: &Package,
    package_name: &str,
    context: &str,
    expected: &[SavedLocal],
    actual: Option<&Value>,
) -> Result<(), String> {
    let locals = match actual {
        Some(Value::Array(locals)) => locals.as_slice(),
        None => &[],
        _ => return Err(format!("{context}: could not decode local variables")),
    };
    if locals.len() != expected.len() {
        return Err(format!("{context}: expected {} locals, read {}", expected.len(), locals.len()));
    }
    for (saved, local) in expected.iter().zip(locals) {
        let context = format!("{context}.{}", saved.name);
        let local = local.as_struct().ok_or_else(|| format!("{context}: invalid local declaration"))?;
        if !matches!(local.get("VarGuid"), Some(Value::Guid(guid)) if guid.to_string() == saved.id)
            || local.get("VarName").and_then(Value::as_str) != Some(saved.name.as_str())
        {
            return Err(format!("{context}: local identity or order differs"));
        }
        if local.get("DefaultValue").and_then(Value::as_str).unwrap_or_default() != saved.default_value {
            return Err(format!("{context}: local default differs"));
        }
        let ty = local.get("VarType").and_then(Value::as_struct)
            .ok_or_else(|| format!("{context}: missing local type"))?;
        let type_str = |field| ty.get(field).and_then(Value::as_str).unwrap_or("None");
        let type_bool = |field| ty.get(field).and_then(Value::as_bool).unwrap_or(false);
        let type_object = |field| {
            object_path(package, package_name, ty.get(field).and_then(Value::as_object).unwrap_or(0))
        };
        let container = ["None", "Array", "Set", "Map"].get(saved.container as usize);
        if type_str("PinCategory") != saved.category
            || type_str("PinSubCategory") != saved.subcategory
            || type_object("PinSubCategoryObject") != saved.type_object
            || container.copied() != Some(type_str("ContainerType"))
            || type_bool("bIsReference") != saved.reference
            || type_bool("bIsConst") != saved.constant
            || type_bool("bIsWeakPointer") != saved.weak
            || saved.map_value.as_ref().is_some_and(|terminal| {
                type_str("PinValueType") != format!("{}:{}", terminal.category, terminal.subcategory)
                    || type_object("PinValueTypeObject") != terminal.type_object
            })
        {
            return Err(format!("{context}: local type differs"));
        }
    }
    Ok(())
}

fn object_path(package: &Package, package_name: &str, index: i32) -> String {
    if index > 0 {
        format!("{package_name}.{}", package.export_rel_path(index))
    } else {
        package.obj_path(index)
    }
}

fn pin_difference(
    package: &Package,
    package_name: &str,
    expected: &SavedPin,
    actual: &Pin,
) -> Option<&'static str> {
    if actual.id.to_string() != expected.id
        || actual.name != expected.name
        || actual.direction != expected.direction
    {
        return Some("pin identity or order differs");
    }
    let ty = &actual.pin_type;
    if ty.category != expected.category
        || ty.sub_category != expected.subcategory
        || ty.container != expected.container
        || object_path(package, package_name, ty.sub_category_object) != expected.type_object
        || expected
            .reference
            .is_some_and(|value| ty.is_reference != value)
        || expected.constant.is_some_and(|value| ty.is_const != value)
        || expected.weak.is_some_and(|value| ty.is_weak != value)
        || expected.map_value.as_ref().is_some_and(|value| {
            ty.value_type.as_ref().is_none_or(|actual| {
                actual.category != value.category
                    || actual.sub_category != value.subcategory
                    || object_path(package, package_name, actual.sub_category_object)
                        != value.type_object
            })
        })
    {
        return Some("pin type differs");
    }
    if actual.default_value != expected.default_value
        || object_path(package, package_name, actual.default_object) != expected.default_object
        || expected.default_text.as_ref().is_some_and(|text| {
            actual
                .default_text
                .as_ref()
                .map(|value| value.display())
                .unwrap_or_default()
                != *text
        })
    {
        return Some("pin default differs");
    }
    if actual.linked_to.len() != expected.links.len()
        || expected
            .links
            .iter()
            .zip(&actual.linked_to)
            .any(|(saved, link)| {
                link.pin.to_string() != saved.pin
                    || object_path(package, package_name, link.node) != saved.node
            })
    {
        return Some("pin connections differ");
    }
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn member_flags_are_independent_and_metadata_markers_can_be_empty() {
        use rust_uasset::property::Property;
        let mut member = StructValue {
            type_name: "BPVariableDescription".into(),
            fields: vec![Property::new("PropertyFlags", Value::UInt(0x0000040000010011))],
            native: false,
        };
        assert_eq!(variable_detail(&member, "blueprintReadOnly").as_deref(), Some("true"));
        assert_eq!(variable_detail(&member, "instanceEditable").as_deref(), Some("false"));
        assert_eq!(variable_detail(&member, "advancedDisplay").as_deref(), Some("true"));
        assert_eq!(variable_detail(&member, "access").as_deref(), Some("public"));
        assert_eq!(variable_detail(&member, "bitmask").as_deref(), Some("false"));
        assert_eq!(variable_detail(&member, "unknown"), None);
        let tag = StructValue {
            type_name: "BPVariableMetaDataEntry".into(),
            fields: vec![Property::new("DataKey", Value::Name("Bitmask".into()))],
            native: false,
        };
        member.fields.push(Property::new("MetaDataArray", Value::Array(vec![Value::Struct(Box::new(tag))])));
        assert_eq!(variable_detail(&member, "bitmask").as_deref(), Some("true"));
    }

    #[test]
    fn verification_input_requires_nonempty_saved_snapshots() {
        assert!(
            verify_json(&b"[]"[..])
                .unwrap_err()
                .contains("no graph snapshots")
        );
        assert!(
            verify_json(&b"{}"[..])
                .unwrap_err()
                .contains("invalid graph snapshots")
        );
    }

    #[test]
    fn verifies_the_current_graph_in_the_saved_package() {
        let directory = tempfile::tempdir().unwrap();
        let file = directory.path().join("WBP_AnimTest.uasset");
        std::fs::write(&file, include_bytes!("../tests/data/WBP_AnimTest.uasset")).unwrap();
        let snapshots = [SavedPackage {
            file: file.clone(),
            package: "/Game/WBP_AnimTest".into(),
            saved_revision: None,
            metadata: vec![],
            graphs: vec![Graph {
                path: "WBP_AnimTest:EventGraph".into(),
                nodes: vec![],
                pins_only: false,
                node_changes: None,
            }],
        }];
        assert!(
            verify(&snapshots)
                .unwrap_err()
                .contains("expected 0 nodes, found 3")
        );
        std::fs::remove_file(file).unwrap();
        assert!(
            verify(&snapshots)
                .unwrap_err()
                .contains("WBP_AnimTest.uasset")
        );
    }

    #[test]
    fn a_graph_match_requires_the_saved_node_position() {
        let directory = tempfile::tempdir().unwrap();
        let file = directory.path().join("WBP_AnimTest.uasset");
        let bytes = include_bytes!("../tests/data/WBP_AnimTest.uasset");
        fs::write(&file, bytes).unwrap();
        let package = Package::from_bytes(bytes.to_vec()).unwrap();
        let graph_index = package.exports.iter().enumerate()
            .find(|(index, _)| package.export_rel_path(*index as i32 + 1) == "WBP_AnimTest:EventGraph")
            .unwrap().0;
        let graph = object::read_object(&package, graph_index);
        let Some(Value::Array(members)) = graph.prop("Nodes") else {
            panic!("missing fixture nodes");
        };
        let index = members.iter().find_map(|value| value.as_object().filter(|index| *index > 0)).unwrap();
        let node = object::read_object(&package, (index - 1) as usize);
        let wrong_x = node.prop("NodePosX").and_then(Value::as_i64).unwrap_or(0) + 1;
        let snapshots = [SavedPackage {
            file,
            package: "/Game/WBP_AnimTest".into(),
            saved_revision: None,
            metadata: vec![],
            graphs: vec![Graph {
                path: "WBP_AnimTest:EventGraph".into(),
                nodes: vec![Node {
                    name: package.export(index).unwrap().object_name.clone(),
                    class: object_path(&package, "/Game/WBP_AnimTest", package.export(index).unwrap().class_index),
                    id: None,
                    x: Some(wrong_x),
                    y: None,
                    pins: vec![],
                    members: BTreeMap::new(),
                    local_variables: None,
                }],
                pins_only: true,
                node_changes: None,
            }],
        }];
        assert!(verify(&snapshots).unwrap_err().contains("node position differs"));
    }

    #[test]
    fn reports_an_overwritten_version_before_comparing_graphs() {
        let directory = tempfile::tempdir().unwrap();
        let file = directory.path().join("Fixture.uasset");
        let saved = blake3::hash(b"version A").to_hex().to_string();
        fs::write(&file, b"version B").unwrap();
        let receipt = [SavedPackage {
            file,
            package: "/Game/Fixture".into(),
            graphs: vec![],
            saved_revision: Some(saved),
            metadata: vec![],
        }];
        let report = verify_packages(&receipt).unwrap();
        assert!(
            matches!(&report[0].outcome, VerificationOutcome::Superseded { current_revision }
            if current_revision == &blake3::hash(b"version B").to_hex().to_string())
        );
        assert!(verify(&receipt).unwrap_err().contains("superseded"));
    }
}
