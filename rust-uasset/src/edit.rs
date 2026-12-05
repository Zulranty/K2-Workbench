//! Edits existing native graph pins while preserving the other serialized exports.

use std::collections::{BTreeMap, BTreeSet};
use std::ops::Range;

use serde::{Deserialize, Serialize};

use crate::errors::{Result, invalid};
use crate::graph::{Pin, PinLayout, PinRef};
use crate::object;
use crate::package::{PACKAGE_FILE_TAG, PKG_COOKED, Package};
use crate::property::Value;
use crate::reader::Guid;
use crate::render::{Ctx, Options, blueprint::node_title};
use crate::versions::{ue4, ue5};

#[derive(Deserialize)]
#[serde(try_from = "PatchInput")]
pub struct Patch {
    pub graph: String,
    pub operations: Vec<Operation>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct PatchInput {
    graph: String,
    operations: Option<Vec<Operation>>,
    ops: Option<Vec<CompactOperation>>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub struct NumberedBatch {
    base: String,
    patches: Vec<NumberedGraphPatch>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct NumberedGraphPatch {
    graph: String,
    #[serde(default, rename = "=")]
    defaults: Vec<(usize, String)>,
    #[serde(default, rename = "-")]
    disconnect: Vec<(usize, usize)>,
    #[serde(default, rename = "+")]
    connect: Vec<(usize, usize)>,
    #[serde(default, rename = "i")]
    replace_input_source: Vec<(usize, usize, usize)>,
    #[serde(default, rename = "o")]
    replace_output_target: Vec<(usize, usize, usize)>,
}

impl TryFrom<PatchInput> for Patch {
    type Error = &'static str;

    fn try_from(input: PatchInput) -> std::result::Result<Self, Self::Error> {
        let operations = match (input.operations, input.ops) {
            (Some(operations), None) => operations,
            (None, Some(ops)) => ops.into_iter().map(Operation::from).collect(),
            _ => return Err("give exactly one of operations or ops"),
        };
        Ok(Self {
            graph: input.graph,
            operations,
        })
    }
}

#[derive(Deserialize)]
#[serde(tag = "op", rename_all = "snake_case", deny_unknown_fields)]
pub enum Operation {
    SetDefault {
        pin: String,
        expect: String,
        value: String,
    },
    Connect {
        from: String,
        to: String,
    },
    Disconnect {
        from: String,
        to: String,
    },
}

#[derive(Deserialize)]
#[serde(untagged)]
enum CompactOperation {
    Literal((LiteralOperator, String, String, String)),
    Connection((ConnectionOperator, String, String)),
}

#[derive(Deserialize)]
enum LiteralOperator {
    #[serde(rename = "=")]
    Set,
}

#[derive(Deserialize)]
enum ConnectionOperator {
    #[serde(rename = "+")]
    Connect,
    #[serde(rename = "-")]
    Disconnect,
}

impl From<CompactOperation> for Operation {
    fn from(operation: CompactOperation) -> Self {
        match operation {
            CompactOperation::Literal((LiteralOperator::Set, pin, expect, value)) => {
                Self::SetDefault { pin, expect, value }
            }
            CompactOperation::Connection((ConnectionOperator::Connect, from, to)) => {
                Self::Connect { from, to }
            }
            CompactOperation::Connection((ConnectionOperator::Disconnect, from, to)) => {
                Self::Disconnect { from, to }
            }
        }
    }
}

#[derive(Serialize)]
pub struct PinInfo {
    graph: String,
    node: String,
    node_id: String,
    pin: String,
    pin_id: String,
    pin_guid: String,
    direction: &'static str,
    category: String,
    sub_category: String,
    default: String,
    links: Vec<String>,
}

struct LocatedPin {
    export: usize,
    pin: Pin,
    node_id: Option<Guid>,
    title: Option<String>,
    layout: PinLayout,
}

pub fn blueprint_names(package: &Package) -> Vec<&str> {
    package
        .exports
        .iter()
        .enumerate()
        .filter_map(|(i, export)| {
            let class = package.class_name(i as i32 + 1);
            (export.is_asset && export.outer_index == 0 && class.ends_with("Blueprint"))
                .then_some(export.object_name.as_str())
        })
        .collect()
}

pub fn blueprint_graph_names(package: &Package) -> Result<BTreeSet<&str>> {
    Ok(blueprint_graphs(package, None)?
        .into_iter()
        .filter_map(|index| package.export(index))
        .map(|entry| entry.object_name.as_str())
        .collect())
}

fn blueprint_graphs(package: &Package, graph: Option<&str>) -> Result<BTreeSet<i32>> {
    let roots = blueprint_names(package);
    if roots.is_empty() {
        return invalid("no saved Blueprint in the package");
    }
    let indices: BTreeSet<_> = package
        .exports
        .iter()
        .enumerate()
        .filter_map(|(index, export)| {
            let id = index as i32 + 1;
            if graph.is_some_and(|name| name != export.object_name
                && !(name.contains(':') && package.export_rel_path(id) == name))
                || !package.class_name(id).ends_with("Graph")
            {
                return None;
            }
            let mut outer_id = export.outer_index;
            for _ in 0..package.exports.len() {
                let outer = package.export(outer_id)?;
                if outer.outer_index == 0 {
                    return roots.contains(&outer.object_name.as_str()).then_some(id);
                }
                outer_id = outer.outer_index;
            }
            None
        })
        .collect();
    if graph.is_some() && indices.len() != 1 {
        return invalid(format!(
            "graph {:?} must resolve to one graph, found {}",
            graph.unwrap(),
            indices.len()
        ));
    }
    Ok(indices)
}

fn pins(package: &Package, graphs: &BTreeSet<i32>) -> Result<Vec<LocatedPin>> {
    let mut result = Vec::new();
    let options = Options::default();
    let context = Ctx { pkg: package, objs: &[], opts: &options, covered: Default::default() };
    for (export, entry) in package.exports.iter().enumerate() {
        if !graphs.contains(&entry.outer_index) {
            continue;
        }
        let mut layouts = Vec::new();
        let node = object::read_object_with_pin_layout(package, export, Some(&mut layouts));
        if node.pins().len() != layouts.len()
            || node
                .errors
                .iter()
                .any(|error| error.starts_with("native data:"))
        {
            return invalid(format!(
                "could not decode pins on {}: {}",
                entry.object_name,
                node.errors.join(", ")
            ));
        }
        let node_id = match node.prop("NodeGuid") {
            Some(Value::Guid(id)) if !id.is_zero() => Some(*id),
            _ => None,
        };
        let mut title = Some(node_title(&context, &node));
        result.extend(
            node.pins()
                .iter()
                .cloned()
                .zip(layouts)
                .map(|(pin, layout)| LocatedPin {
                    export,
                    pin,
                    node_id,
                    title: title.take(),
                    layout,
                }),
        );
    }
    Ok(result)
}

fn pin_address(node: Option<Guid>, pin: Guid) -> String {
    match node {
        Some(node) => format!("{node}:{pin}"),
        None => pin.to_string(),
    }
}

struct PinAddresses {
    ids: Vec<String>,
    short_ids: BTreeMap<String, usize>,
}

impl PinAddresses {
    fn new(pins: &[LocatedPin]) -> Self {
        let mut ids: Vec<_> = pins
            .iter()
            .map(|row| pin_address(row.node_id, row.pin.id))
            .collect();
        let candidates: Vec<_> = ids
            .iter()
            .map(|id| format!("@{}", &blake3::hash(id.as_bytes()).to_hex()[..8]))
            .collect();
        let mut counts = BTreeMap::new();
        for id in &candidates {
            *counts.entry(id.as_str()).or_insert(0) += 1;
        }

        let mut short_ids = BTreeMap::new();
        for (index, id) in candidates.iter().enumerate() {
            if counts[id.as_str()] == 1 {
                ids[index].clone_from(id);
                short_ids.insert(id.clone(), index);
            }
        }
        Self { ids, short_ids }
    }

    fn numbered_order(&self) -> Vec<usize> {
        let mut order: Vec<_> = (0..self.ids.len()).collect();
        order.sort_by(|&left, &right| self.ids[left].cmp(&self.ids[right]));
        order
    }
}

pub fn graph_pin_numbers(package: &Package, graph: &str) -> Result<BTreeMap<String, usize>> {
    let graphs = blueprint_graphs(package, Some(graph))?;
    let pins = pins(package, &graphs)?;
    Ok(pin_numbers(&pins))
}

fn pin_numbers(pins: &[LocatedPin]) -> BTreeMap<String, usize> {
    let addresses = PinAddresses::new(pins);
    let order = addresses.numbered_order();
    let mut numbers = BTreeMap::new();
    for (number, &index) in order.iter().enumerate() {
        let id = &addresses.ids[index];
        let duplicate = number
            .checked_sub(1)
            .is_some_and(|n| addresses.ids[order[n]] == *id)
            || order
                .get(number + 1)
                .is_some_and(|&index| addresses.ids[index] == *id);
        if !duplicate {
            numbers.insert(id.clone(), number);
        }
    }
    numbers
}

#[derive(Serialize)]
pub struct CompactGraph<'a> {
    graph: &'a str,
    node_layout: [&'static str; 2],
    input: [&'static str; 3],
    output: [&'static str; 3],
    default_type: &'static str,
    nodes: BTreeMap<&'a str, CompactNode>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    titles: BTreeMap<&'a str, String>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    types: BTreeMap<String, String>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    input_links: BTreeMap<String, Vec<String>>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    refs: BTreeMap<String, (&'a str, String)>,
}

#[derive(Deserialize, Serialize)]
pub struct KnownNode {
    name: String,
    guid: Option<String>,
}

impl KnownNode {
    pub fn name(&self) -> &str {
        &self.name
    }
}

pub struct KnownRefresh<'a> {
    pub snapshot: CompactGraph<'a>,
    pub selection: Vec<KnownNode>,
    pub removed_nodes: Vec<String>,
}

#[derive(Serialize)]
pub struct NodeIndex<'a> {
    graph: &'a str,
    nodes: BTreeMap<&'a str, String>,
}

pub fn list_node_index<'a>(package: &'a Package, graph: &'a str) -> Result<NodeIndex<'a>> {
    let graphs = blueprint_graphs(package, Some(graph))?;
    let context = Ctx {
        pkg: package,
        objs: &[],
        opts: &Options::default(),
        covered: Default::default(),
    };
    let mut nodes = BTreeMap::new();
    for (index, export) in package.exports.iter().enumerate() {
        if graphs.contains(&export.outer_index) {
            let node = object::read_object(package, index);
            if !node.pins().is_empty() {
                nodes.insert(export.object_name.as_str(), node_title(&context, &node));
            }
        }
    }
    Ok(NodeIndex { graph, nodes })
}

#[derive(Default, Serialize)]
struct CompactNode(Vec<CompactInput>, Vec<CompactOutput>);

#[derive(Serialize)]
struct CompactInput(
    String,
    #[serde(skip_serializing_if = "Option::is_none")] Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")] Option<String>,
);

#[derive(Serialize)]
struct CompactOutput(
    String,
    #[serde(skip_serializing_if = "Option::is_none")] Option<String>,
    #[serde(skip_serializing_if = "Vec::is_empty")] Vec<String>,
);

pub fn list_compact_pins<'a>(package: &'a Package, graph: &'a str) -> Result<CompactGraph<'a>> {
    let graphs = blueprint_graphs(package, Some(graph))?;
    let locations = pins(package, &graphs)?;
    Ok(compact_pins(package, graph, &locations, None, false))
}

pub fn list_selected_pins<'a>(
    package: &'a Package,
    graph: &'a str,
    requested: &[&str],
) -> Result<CompactGraph<'a>> {
    if requested.is_empty() {
        return list_compact_pins(package, graph);
    }
    select_known_pins(package, graph, requested).map(|(snapshot, _)| snapshot)
}

fn node_identities<'a>(
    package: &'a Package,
    locations: &[LocatedPin],
) -> BTreeMap<&'a str, Option<String>> {
    let mut identities = BTreeMap::new();
    for row in locations {
        identities
            .entry(package.exports[row.export].object_name.as_str())
            .or_insert_with(|| row.node_id.map(|guid| guid.to_string()));
    }
    identities
}

pub fn select_known_pins<'a>(
    package: &'a Package,
    graph: &'a str,
    requested: &[&str],
) -> Result<(CompactGraph<'a>, Vec<KnownNode>)> {
    let graphs = blueprint_graphs(package, Some(graph))?;
    let locations = pins(package, &graphs)?;
    let filter: BTreeSet<_> = requested.iter().copied().collect();
    let identities = node_identities(package, &locations);
    let mut known = Vec::new();
    for name in &filter {
        let Some(guid) = identities.get(name) else {
            return invalid(format!("node {name:?} has no pins in graph {graph:?}"));
        };
        known.push(KnownNode {
            name: (*name).to_owned(),
            guid: guid.clone(),
        });
    }
    Ok((
        compact_pins(package, graph, &locations, Some(&filter), false),
        known,
    ))
}

pub fn find_graph_pins<'a>(
    package: &'a Package,
    graph: &'a str,
    query: &str,
) -> Result<(CompactGraph<'a>, Vec<KnownNode>)> {
    let result = GraphRead::open(package, graph)?.view(package, graph, Some(query), None)?;
    Ok((result.snapshot, result.selection))
}

fn find_in_graph<'a>(
    package: &'a Package, graph: &'a str, query: &str, known: Option<&[KnownNode]>, locations: &[LocatedPin],
) -> Result<KnownRefresh<'a>> {
    let index: BTreeMap<_, _> = locations.iter().filter_map(|row| {
        row.title.as_ref().map(|title| (package.exports[row.export].object_name.as_str(), title))
    }).collect();
    let mut names = BTreeSet::new();
    for query in query.split(',').map(str::trim) {
        if query.is_empty() {
            return invalid("give a node name or title between commas");
        }
        if let Some((&name, _)) = index.iter()
            .find(|(name, _)| name.eq_ignore_ascii_case(query))
        {
            names.insert(name);
            continue;
        }
        let needle = compact_search_text(query);
        let mut matches = index.iter()
            .filter_map(|(&name, title)| {
                (compact_search_text(name).contains(&needle) || compact_search_text(title).contains(&needle))
                    .then_some(name)
            })
            .peekable();
        if matches.peek().is_none() && known.is_none() {
            return invalid(format!("no nodes matching {query:?} in graph {graph:?}"));
        }
        names.extend(matches);
    }
    let selection: Vec<_> = node_identities(package, locations).into_iter()
        .filter(|(name, _)| names.contains(name))
        .map(|(name, guid)| KnownNode { name: name.into(), guid }).collect();
    let removed_nodes = removed_nodes(known.unwrap_or_default(), &selection);
    Ok(KnownRefresh {
        snapshot: compact_pins(package, graph, locations, Some(&names), false),
        selection,
        removed_nodes,
    })
}

fn compact_search_text(text: &str) -> String {
    text.to_lowercase().split_whitespace().collect()
}

pub struct GraphRead {
    graphs: BTreeSet<i32>,
    pins: Vec<LocatedPin>,
}

pub struct CanonicalGraphView<'a> {
    pub snapshot: Option<CompactGraph<'a>>,
    pub selection: Vec<KnownNode>,
    pub ids: BTreeMap<String, String>,
    pub titles: BTreeMap<String, String>,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum SummaryFields {
    All,
    Nodes,
    Links,
    Values,
}

impl SummaryFields {
    pub fn projection(self) -> Option<&'static str> {
        match self {
            Self::All => None,
            Self::Nodes => Some("nodes"),
            Self::Links => Some("links"),
            Self::Values => Some("values"),
        }
    }
}

fn canonical_node_ids(guids: &BTreeMap<&str, Option<Guid>>) -> BTreeMap<String, String> {
    let mut counts = BTreeMap::new();
    for guid in guids.values().flatten() {
        *counts.entry(guid.to_string()).or_insert(0) += 1;
    }
    let unique: Vec<_> = counts
        .iter()
        .filter_map(|(id, count)| (*count == 1).then_some(id))
        .collect();
    let length = (8..=32)
        .find(|length| {
            unique
                .iter()
                .map(|id| &id[..*length])
                .collect::<BTreeSet<_>>()
                .len()
                == unique.len()
        })
        .unwrap_or(32);
    guids
        .iter()
        .map(|(name, guid)| {
            let id = guid
                .map(|guid| guid.to_string())
                .filter(|id| counts.get(id) == Some(&1));
            (
                (*name).into(),
                id.map_or_else(|| (*name).into(), |id| id[..length].into()),
            )
        })
        .collect()
}

#[cfg(test)]
mod canonical_node_tests {
    use super::*;

    #[test]
    fn canonical_ids_extend_collisions_and_fall_back_for_unusable_guids() {
        let duplicate = Guid::from_u32s(0xFF00_0000, 0, 0, 0);
        let ids = canonical_node_ids(&BTreeMap::from([
            (
                "First",
                Some(Guid::from_u32s(0xABCD_EF12, 0x1000_0000, 0, 0)),
            ),
            (
                "Second",
                Some(Guid::from_u32s(0xABCD_EF12, 0x2000_0000, 0, 0)),
            ),
            ("Duplicate1", Some(duplicate)),
            ("Duplicate2", Some(duplicate)),
            ("Missing", None),
        ]));
        assert_eq!(ids["First"], "ABCDEF121");
        assert_eq!(ids["Second"], "ABCDEF122");
        assert_eq!(ids["Duplicate1"], "Duplicate1");
        assert_eq!(ids["Duplicate2"], "Duplicate2");
        assert_eq!(ids["Missing"], "Missing");
    }
}

impl GraphRead {
    pub fn open(package: &Package, graph: &str) -> Result<Self> {
        let graphs = graph_indices(package, graph)?;
        let pins = pins(package, &graphs)?;
        Ok(Self { graphs, pins })
    }

    pub fn open_nodes(package: &Package, graph: &str) -> Result<Self> {
        Ok(Self { graphs: graph_indices(package, graph)?, pins: Vec::new() })
    }

    pub fn numbers(&self) -> BTreeMap<String, usize> {
        pin_numbers(&self.pins)
    }

    pub fn view<'a>(
        &self,
        package: &'a Package,
        graph: &'a str,
        query: Option<&str>,
        known: Option<&[KnownNode]>,
    ) -> Result<KnownRefresh<'a>> {
        if self.graphs.is_empty() && known.is_none() {
            return invalid(format!(
                "graph {graph:?} must resolve to one graph, found 0"
            ));
        }
        if let Some(query) = query {
            return find_in_graph(package, graph, query, known, &self.pins);
        }
        let selection: Vec<_> = node_identities(package, &self.pins)
            .into_iter()
            .map(|(name, guid)| KnownNode {
                name: name.into(),
                guid,
            })
            .collect();
        let removed_nodes = removed_nodes(known.unwrap_or_default(), &selection);
        Ok(KnownRefresh {
            snapshot: compact_pins(package, graph, &self.pins, None, true),
            selection,
            removed_nodes,
        })
    }

    pub fn canonical_view<'a>(
        &self,
        package: &'a Package,
        graph: &'a str,
        query: Option<&str>,
        known: bool,
        fields: SummaryFields,
    ) -> Result<CanonicalGraphView<'a>> {
        self.canonical_view_with_scope(package, graph, query, known, fields, false)
    }

    pub fn diff_view<'a>(
        &self,
        package: &'a Package,
        graph: &'a str,
    ) -> Result<CanonicalGraphView<'a>> {
        self.canonical_view_with_scope(package, graph, None, false, SummaryFields::All, true)
    }

    fn canonical_view_with_scope<'a>(
        &self,
        package: &'a Package,
        graph: &'a str,
        query: Option<&str>,
        known: bool,
        fields: SummaryFields,
        saved_defaults: bool,
    ) -> Result<CanonicalGraphView<'a>> {
        if self.graphs.is_empty() && !known {
            return invalid(format!(
                "graph {graph:?} must resolve to one graph, found 0"
            ));
        }
        let mut metadata: BTreeMap<_, _> = self
            .pins
            .iter()
            .filter_map(|row| {
                row.title
                    .as_ref()
                    .map(|title| (row.export, (row.node_id, title.clone())))
            })
            .collect();
        let context = Ctx {
            pkg: package,
            objs: &[],
            opts: &Options::default(),
            covered: Default::default(),
        };
        let mut nodes = BTreeMap::new();
        for root in &self.graphs {
            let graph_object = object::read_object(package, (*root - 1) as usize);
            let members = match graph_object.prop("Nodes") {
                Some(Value::Array(members)) => members.as_slice(),
                None if graph_object.errors.is_empty() => &[],
                _ => return invalid(format!("could not read the node list for {graph:?}")),
            };
            for entry in members {
                let Value::Object(index) = entry else {
                    continue;
                };
                let Some(export) = package.export(*index) else {
                    continue;
                };
                let export_index = (*index - 1) as usize;
                let node = metadata.remove(&export_index).unwrap_or_else(|| {
                    let node = if fields == SummaryFields::Nodes {
                        object::read_object_properties(package, export_index)
                    } else {
                        object::read_object(package, export_index)
                    };
                    let guid = match node.prop("NodeGuid") {
                        Some(Value::Guid(id)) if !id.is_zero() => Some(*id),
                        _ => None,
                    };
                    (guid, node_title(&context, &node))
                });
                nodes.insert(
                    export.object_name.as_str(),
                    (node, package.class_name(*index)),
                );
            }
        }
        let guids = nodes
            .iter()
            .map(|(&name, ((guid, _), _))| (name, *guid))
            .collect();
        let ids = canonical_node_ids(&guids);
        let mut names = BTreeSet::new();
        if let Some(query) = query {
            for term in query.split(',').map(str::trim) {
                if term.is_empty() {
                    return invalid("give a node name or title between commas");
                }
                if let Some((&name, _)) = nodes
                    .iter()
                    .find(|(name, _)| name.eq_ignore_ascii_case(term))
                {
                    names.insert(name);
                    continue;
                }
                let needle = compact_search_text(term);
                let guid = term.len() >= 8 && term.bytes().all(|byte| byte.is_ascii_hexdigit());
                names.extend(
                    nodes
                        .iter()
                        .filter_map(|(&name, ((node_guid, title), class))| {
                            let matches_id = guid
                                && node_guid.is_some_and(|id| {
                                    id.to_string().to_ascii_lowercase().starts_with(&needle)
                                });
                            (matches_id
                                || [name, title, class]
                                    .iter()
                                    .any(|text| compact_search_text(text).contains(&needle)))
                            .then_some(name)
                        }),
                );
            }
        } else {
            names.extend(nodes.keys().copied());
        }
        let selection = names
            .iter()
            .map(|&name| KnownNode {
                name: name.into(),
                guid: guids[name].map(|guid| guid.to_string()),
            })
            .collect();
        let titles = names
            .iter()
            .map(|&name| (name.to_owned(), (nodes[name].0).1.clone()))
            .collect();
        Ok(CanonicalGraphView {
            snapshot: (fields != SummaryFields::Nodes).then(|| compact_pins_with_fields(
                package, graph, &self.pins, Some(&names), query.is_none() && !saved_defaults, fields, saved_defaults,
            )),
            selection,
            ids,
            titles,
        })
    }
}

pub fn refresh_known_pins<'a>(
    package: &'a Package,
    graph: &'a str,
    known: &[KnownNode],
) -> Result<KnownRefresh<'a>> {
    refresh_pins(package, graph, known, false)
}

pub fn read_graph_pins<'a>(
    package: &'a Package,
    graph: &'a str,
    previous: Option<&[KnownNode]>,
) -> Result<KnownRefresh<'a>> {
    if let Some(known) = previous {
        return refresh_pins(package, graph, known, true);
    }
    let graphs = blueprint_graphs(package, Some(graph))?;
    let locations = pins(package, &graphs)?;
    let selection = node_identities(package, &locations)
        .into_iter()
        .map(|(name, guid)| KnownNode {
            name: name.to_owned(),
            guid,
        })
        .collect();
    Ok(KnownRefresh {
        snapshot: compact_pins(package, graph, &locations, None, true),
        selection,
        removed_nodes: Vec::new(),
    })
}

fn refresh_pins<'a>(
    package: &'a Package,
    graph: &'a str,
    known: &[KnownNode],
    graph_wide: bool,
) -> Result<KnownRefresh<'a>> {
    let graphs = graph_indices(package, graph)?;
    let locations = pins(package, &graphs)?;
    let identities = node_identities(package, &locations);
    let mut by_guid = BTreeMap::new();
    for (&name, guid) in &identities {
        if let Some(guid) = guid.as_deref() {
            by_guid
                .entry(guid)
                .and_modify(|name| *name = None)
                .or_insert(Some(name));
        }
    }
    let mut filter = BTreeSet::new();
    let mut removed_nodes = Vec::new();
    for node in known {
        let name = match node.guid.as_deref() {
            Some(guid) => by_guid.get(guid).copied().flatten(),
            None => identities
                .get_key_value(node.name.as_str())
                .filter(|(_, guid)| guid.is_none())
                .map(|(&name, _)| name),
        };
        if let Some(name) = name {
            filter.insert(name);
        } else {
            removed_nodes.push(node.name.clone());
        }
    }
    let selection = identities
        .iter()
        .filter(|entry| graph_wide || filter.contains(*entry.0))
        .map(|(&name, guid)| KnownNode {
            name: name.to_owned(),
            guid: guid.clone(),
        })
        .collect();
    Ok(KnownRefresh {
        snapshot: compact_pins(
            package,
            graph,
            &locations,
            (!graph_wide).then_some(&filter),
            graph_wide,
        ),
        selection,
        removed_nodes,
    })
}

fn graph_indices(package: &Package, graph: &str) -> Result<BTreeSet<i32>> {
    let mut graphs = blueprint_graphs(package, None)?;
    graphs.retain(|&index| package.export(index).is_some_and(|entry| entry.object_name == graph)
        || (graph.contains(':') && package.export_rel_path(index) == graph));
    if graphs.len() > 1 {
        return invalid(format!("graph {graph:?} must resolve to one graph, found {}", graphs.len()));
    }
    Ok(graphs)
}

pub fn removed_nodes(known: &[KnownNode], selection: &[KnownNode]) -> Vec<String> {
    let current: BTreeSet<_> = selection.iter()
        .map(|node| (node.guid.is_some(), node.guid.as_deref().unwrap_or(&node.name))).collect();
    known.iter().filter(|node| {
        !current.contains(&(node.guid.is_some(), node.guid.as_deref().unwrap_or(&node.name)))
    }).map(|node| node.name.clone()).collect()
}

fn compact_pins<'a>(
    package: &'a Package,
    graph: &'a str,
    locations: &[LocatedPin],
    filter: Option<&BTreeSet<&str>>,
    lean: bool,
) -> CompactGraph<'a> {
    compact_pins_with_fields(package, graph, locations, filter, lean, SummaryFields::All, false)
}

fn compact_pins_with_fields<'a>(
    package: &'a Package,
    graph: &'a str,
    locations: &[LocatedPin],
    filter: Option<&BTreeSet<&str>>,
    lean: bool,
    fields: SummaryFields,
    saved_defaults: bool,
) -> CompactGraph<'a> {
    let addresses = PinAddresses::new(locations);
    let node_name = |row: &LocatedPin| package.exports[row.export].object_name.as_str();
    let selected = |row: &LocatedPin| {
        filter.is_none_or(|names| names.contains(node_name(row)))
            && (!lean || visible_in_graph(&row.pin))
    };
    let by_pin: BTreeMap<_, _> = locations
        .iter()
        .zip(&addresses.ids)
        .filter(|_| fields != SummaryFields::Values)
        .map(|(row, id)| ((row.pin.owning_node, row.pin.id.0), (row, id)))
        .collect();

    let mut nodes: BTreeMap<_, CompactNode> = BTreeMap::new();
    let mut types = BTreeMap::new();
    let mut input_links = BTreeMap::new();
    let mut inferred_inputs = BTreeMap::<String, Vec<&str>>::new();
    let mut refs = BTreeMap::new();
    for (row, id) in locations.iter().zip(&addresses.ids) {
        if !selected(row) {
            continue;
        }
        let pin = &row.pin;
        if fields == SummaryFields::Values
            && (pin.direction != 0 || !pin.linked_to.is_empty() || pin.pin_type.category == "exec")
        {
            continue;
        }
        let links: Vec<_> = pin
            .linked_to
            .iter()
            .filter(|_| fields != SummaryFields::Values)
            .map(|link| match by_pin.get(&(link.node, link.pin.0)) {
                Some((other, id)) => {
                    if !selected(other) {
                        refs.entry((*id).clone())
                            .or_insert_with(|| (node_name(other), other.pin.name.clone()));
                    }
                    (*id).clone()
                }
                None => link.pin.to_string(),
            })
            .collect();
        let node = nodes.entry(node_name(row)).or_default();
        let label = format!("{id}.{}", pin.name);
        let ty = &pin.pin_type;
        let category = &ty.category;
        if saved_defaults {
            if let Some(detail) = saved_pin_type(package, ty) {
                types.insert(id.clone(), detail);
            }
        } else if fields == SummaryFields::All && (ty.sub_category_object != 0 || ty.container != 0 || ty.is_reference) {
            let mut detail = if ty.sub_category_object != 0 {
                package.obj_path(ty.sub_category_object)
            } else {
                category.clone()
            };
            if let Some(value) = &ty.value_type {
                let value = if value.sub_category_object != 0 {
                    package.obj_path(value.sub_category_object)
                } else {
                    value.category.clone()
                };
                detail = format!("{detail}->{value}");
            }
            if let Some(container) = [None, Some("[]"), Some("{}"), Some(" map")].get(ty.container as usize).copied().flatten() {
                detail.push_str(container);
            }
            if ty.is_reference {
                detail.push('&');
            }
            types.insert(id.clone(), detail);
        }
        if pin.direction == 1 {
            for link in &links {
                inferred_inputs.entry(link.clone()).or_default().push(id);
            }
            node.1.push(CompactOutput(
                label,
                (category != "exec").then(|| category.clone()),
                links,
            ));
        } else {
            let default = if fields != SummaryFields::Links && (saved_defaults || pin.linked_to.is_empty()) {
                if pin.default_object != 0 {
                    Some(package.obj_path(pin.default_object))
                } else if let Some(text) = &pin.default_text {
                    Some(text.display())
                } else {
                    (!pin.default_value.is_empty()).then(|| pin.default_value.clone())
                }
            } else { None };
            // A literal in the third column always has an explicit type in the second.
            let category = (category != "exec" || default.is_some()).then(|| category.clone());
            node.0.push(CompactInput(label, category, default));
            input_links.insert(id.clone(), links);
        }
    }
    // Keep multi-source and inconsistent links independent of node iteration order.
    input_links.retain(|id, actual| {
        let inferred = inferred_inputs.get(id).map_or(&[][..], Vec::as_slice);
        actual.len() > 1
            || actual
                .iter()
                .map(String::as_str)
                .ne(inferred.iter().copied())
    });
    let titles = locations.iter().filter_map(|row| {
        let title = row.title.as_ref()?;
        let name = node_name(row);
        (nodes.contains_key(name)
            && (title.starts_with("Call ") || title.starts_with("Get ") || title.starts_with("Set ")
                || title.starts_with("Cast ") || title.starts_with("Macro ") || title.starts_with("Event ")))
            .then(|| (name, title.clone()))
    }).collect();
    CompactGraph {
        graph,
        node_layout: ["input", "output"],
        input: ["id.pin", "type?", "default?"],
        output: ["id.pin", "type?", "targets?"],
        default_type: "exec",
        nodes,
        titles,
        types,
        input_links,
        refs,
    }
}

fn saved_pin_type(package: &Package, ty: &crate::graph::PinType) -> Option<String> {
    let mut detail = Vec::new();
    if !ty.sub_category.is_empty() && ty.sub_category != "None" {
        detail.push(ty.sub_category.clone());
    }
    if ty.sub_category_object != 0 {
        detail.push(package.obj_path(ty.sub_category_object));
    }
    if let Some(container) = [None, Some("array"), Some("set"), Some("map")].get(ty.container as usize).copied().flatten() {
        detail.push(container.into());
    }
    if let Some(value) = &ty.value_type {
        let object = (value.sub_category_object != 0)
            .then(|| package.obj_path(value.sub_category_object)).unwrap_or_default();
        detail.push(format!("value({},{},{object})", value.category, value.sub_category));
    }
    for (flag, name) in [(ty.is_reference, "ref"), (ty.is_weak, "weak"), (ty.is_const, "const")] {
        if flag { detail.push(name.into()); }
    }
    if !ty.member_name.is_empty() && ty.member_name != "None" {
        let parent = (ty.member_parent != 0).then(|| package.obj_path(ty.member_parent)).unwrap_or_default();
        detail.push(format!("member({parent},{},{})", ty.member_name, ty.member_guid));
    }
    (!detail.is_empty()).then(|| detail.join(":"))
}

fn visible_in_graph(pin: &Pin) -> bool {
    !pin.linked_to.is_empty()
        || (pin.direction == 0
            && !pin.hidden
            && !pin.orphaned
            && (!pin.default_value.is_empty()
                || pin.default_object != 0
                || pin.default_text.is_some()
                || matches!(
                    pin.pin_type.category.as_str(),
                    "bool"
                        | "byte"
                        | "int"
                        | "int64"
                        | "real"
                        | "double"
                        | "float"
                        | "name"
                        | "string"
                )))
}

pub fn list_pins(package: &Package, graph: Option<&str>) -> Result<Vec<PinInfo>> {
    let graphs = blueprint_graphs(package, graph)?;
    let locations = pins(package, &graphs)?;
    let node_ids: BTreeMap<_, _> = locations
        .iter()
        .filter_map(|row| row.node_id.map(|guid| (row.pin.owning_node, guid)))
        .collect();
    let mut rows = Vec::new();
    for LocatedPin {
        export,
        pin,
        node_id,
        ..
    } in locations
    {
        let entry = &package.exports[export];
        rows.push(PinInfo {
            graph: package
                .export(entry.outer_index)
                .unwrap()
                .object_name
                .clone(),
            node: entry.object_name.clone(),
            node_id: node_id.map_or_else(String::new, |guid| guid.to_string()),
            pin: pin.name,
            pin_id: pin_address(node_id, pin.id),
            pin_guid: pin.id.to_string(),
            direction: if pin.direction == 1 {
                "output"
            } else {
                "input"
            },
            category: pin.pin_type.category,
            sub_category: pin.pin_type.sub_category,
            default: pin.default_value,
            links: pin
                .linked_to
                .iter()
                .map(|link| pin_address(node_ids.get(&link.node).copied(), link.pin))
                .collect(),
        });
    }
    Ok(rows)
}

fn find_pin(pins: &[LocatedPin], addresses: &PinAddresses, id: &str) -> Result<usize> {
    if id.starts_with('@') {
        return addresses
            .short_ids
            .get(&id.to_ascii_lowercase())
            .copied()
            .ok_or_else(|| {
                crate::errors::ParseError::Invalid(format!(
                    "unknown or ambiguous short pin ID {id}; refresh pins --compact for this graph"
                ))
            });
    }
    let mut matching = pins.iter().enumerate().filter(|(_, row)| {
        if id.contains(':') {
            pin_address(row.node_id, row.pin.id).eq_ignore_ascii_case(id)
        } else {
            row.pin.id.to_string().eq_ignore_ascii_case(id)
        }
    });
    match (matching.next(), matching.next()) {
        (Some((index, _)), None) => Ok(index),
        _ => invalid(format!(
            "pin {id} must uniquely identify a pin in the selected graph; use node GUID:pin GUID"
        )),
    }
}

fn check_literal(pin: &Pin, value: &str) -> Result<()> {
    if pin.direction != 0
        || !pin.linked_to.is_empty()
        || pin.orphaned
        || pin.parent_pin.is_some()
        || !pin.sub_pins.is_empty()
        || pin.default_object != 0
        || pin.default_text.is_some()
        || pin.pin_type.container != 0
        || pin.pin_type.sub_category_object != 0
        || pin.pin_type.is_reference
        || pin.not_connectable
    {
        return invalid(format!(
            "pin {} is not a standalone input literal",
            pin.name
        ));
    }
    let valid = match pin.pin_type.category.as_str() {
        "bool" => matches!(value, "true" | "false"),
        "byte" => value.parse::<u8>().is_ok(),
        "int" => value.parse::<i32>().is_ok(),
        "int64" => value.parse::<i64>().is_ok(),
        "real" if pin.pin_type.sub_category == "float" => {
            value.parse::<f32>().is_ok_and(f32::is_finite)
        }
        "real" | "double" => value.parse::<f64>().is_ok_and(f64::is_finite),
        "float" => value.parse::<f32>().is_ok_and(f32::is_finite),
        "name" | "string" => !value.contains('\0'),
        _ => false,
    };
    if !valid {
        return invalid(format!(
            "unsupported literal {:?} for {} pin {}",
            value, pin.pin_type.category, pin.name
        ));
    }
    Ok(())
}

fn rewire(from: &mut Pin, to: &mut Pin, connect: bool) -> Result<()> {
    if from.owning_node == to.owning_node || from.direction != 1 || to.direction != 0 {
        return invalid(
            "wiring requires an output and an input on different nodes in the same graph",
        );
    }
    let from_ref = PinRef {
        node: from.owning_node,
        pin: from.id,
    };
    let to_ref = PinRef {
        node: to.owning_node,
        pin: to.id,
    };
    let from_count = from
        .linked_to
        .iter()
        .filter(|link| **link == to_ref)
        .count();
    let to_count = to
        .linked_to
        .iter()
        .filter(|link| **link == from_ref)
        .count();
    match (connect, from_count, to_count) {
        (false, 1, 1) => {
            from.linked_to.retain(|link| *link != to_ref);
            to.linked_to.retain(|link| *link != from_ref);
        }
        (true, 0, 0) => {
            if from.pin_type != to.pin_type
                || matches!(
                    from.pin_type.category.as_str(),
                    "wildcard" | "delegate" | "mcdelegate"
                )
                || [from as &Pin, to as &Pin].iter().any(|pin| {
                    pin.orphaned
                        || pin.not_connectable
                        || pin.parent_pin.is_some()
                        || !pin.sub_pins.is_empty()
                })
                || (from.is_exec() && !from.linked_to.is_empty())
                || (!to.is_exec() && !to.linked_to.is_empty())
            {
                return invalid(
                    "connection requires compatible pins and free single-link endpoints",
                );
            }
            from.linked_to.push(to_ref);
            to.linked_to.push(from_ref);
        }
        _ => return invalid("connection does not have the expected state on both pins"),
    }
    Ok(())
}

pub fn apply_batch(package: &Package, patches: &[Patch]) -> Result<Vec<u8>> {
    let Some((first, remaining)) = patches.split_first() else {
        return invalid("patch batch is empty");
    };
    let apply_graph = |package: &Package, patch: &Patch| {
        apply(package, patch).map_err(|error| {
            crate::errors::ParseError::Invalid(format!("graph {:?}: {error}", patch.graph))
        })
    };
    let mut bytes = apply_graph(package, first)?;
    for patch in remaining {
        let package = Package::from_bytes(bytes)?;
        bytes = apply_graph(&package, patch)?;
    }
    Ok(bytes)
}

pub fn apply_numbered_batch(package: &Package, batch: &NumberedBatch) -> Result<Vec<u8>> {
    let revision = blake3::Hash::from_hex(&batch.base).map_err(|_| {
        crate::errors::ParseError::Invalid(
            "base must be the full BLAKE3 hash from --numbered".into(),
        )
    })?;
    if blake3::hash(&package.data) != revision {
        return invalid("asset does not match the patch base; read a fresh --numbered snapshot");
    }
    let mut patches = Vec::new();
    for graph in &batch.patches {
        let graph_ids = blueprint_graphs(package, Some(&graph.graph))?;
        let pins = pins(package, &graph_ids)?;
        let addresses = PinAddresses::new(&pins);
        let order = addresses.numbered_order();
        let lookup = |number: usize| {
            order.get(number).copied().ok_or_else(|| {
                crate::errors::ParseError::Invalid(format!(
                    "pin number {number} is outside graph {:?}",
                    graph.graph
                ))
            })
        };
        let name = |number| lookup(number).map(|index| addresses.ids[index].clone());

        let mut removed = graph.disconnect.clone();
        let mut added = graph.connect.clone();
        for &(output, old_input, new_input) in &graph.replace_output_target {
            removed.push((output, old_input));
            added.push((output, new_input));
        }
        for &(input, old_output, new_output) in &graph.replace_input_source {
            removed.push((old_output, input));
            added.push((new_output, input));
        }

        let mut operations = Vec::new();
        for (from, to) in removed {
            operations.push(Operation::Disconnect {
                from: name(from)?,
                to: name(to)?,
            });
        }
        for (pin, value) in &graph.defaults {
            let index = lookup(*pin)?;
            operations.push(Operation::SetDefault {
                pin: addresses.ids[index].clone(),
                expect: pins[index].pin.default_value.clone(),
                value: value.clone(),
            });
        }
        for (from, to) in added {
            operations.push(Operation::Connect {
                from: name(from)?,
                to: name(to)?,
            });
        }
        patches.push(Patch {
            graph: graph.graph.clone(),
            operations,
        });
    }
    apply_batch(package, &patches)
}

pub fn apply(package: &Package, patch: &Patch) -> Result<Vec<u8>> {
    let graph = blueprint_graphs(package, Some(&patch.graph))?;
    let mut pins = pins(package, &graph)?;
    let addresses = PinAddresses::new(&pins);
    let mut changed_defaults = BTreeSet::new();
    let mut changed_links = BTreeSet::new();
    if patch.operations.is_empty() {
        return invalid("patch has no operations");
    }
    for operation in &patch.operations {
        match operation {
            Operation::SetDefault { pin, expect, value } => {
                let index = find_pin(&pins, &addresses, pin)?;
                let target = &mut pins[index].pin;
                if target.default_value != *expect {
                    return invalid(format!(
                        "pin {pin} expected {expect:?}, found {:?}",
                        target.default_value
                    ));
                }
                check_literal(target, value)?;
                if target.default_value != *value {
                    target.default_value.clone_from(value);
                    changed_defaults.insert(index);
                }
            }
            Operation::Connect { from, to } | Operation::Disconnect { from, to } => {
                let indices = [
                    find_pin(&pins, &addresses, from)?,
                    find_pin(&pins, &addresses, to)?,
                ];
                let (left, right) = match indices {
                    [a, b] if a < b => {
                        let (before, after) = pins.split_at_mut(b);
                        (&mut before[a], &mut after[0])
                    }
                    [a, b] if a > b => {
                        let (before, after) = pins.split_at_mut(a);
                        (&mut after[0], &mut before[b])
                    }
                    _ => return invalid("connection needs two different pins"),
                };
                for endpoint in [&*left, &*right] {
                    let bytes = &package.data[endpoint.layout.links.clone()];
                    if bytes.len() < 4
                        || (bytes.len() - 4) % 24 != 0
                        || bytes[4..].chunks_exact(24).any(|link| link[..4] != [0; 4])
                    {
                        return invalid(
                            "cannot edit an array with unresolved or null pin references",
                        );
                    }
                }
                rewire(
                    &mut left.pin,
                    &mut right.pin,
                    matches!(operation, Operation::Connect { .. }),
                )?;
                changed_links.extend(indices);
            }
        }
    }

    let mut replacements = BTreeMap::<usize, Vec<Replacement>>::new();
    for index in &changed_defaults {
        let target = &pins[*index];
        replacements
            .entry(target.export)
            .or_default()
            .push(Replacement {
                span: target.layout.default.clone(),
                bytes: encode_fstring(&target.pin.default_value)?,
            });
    }
    for index in &changed_links {
        let target = &pins[*index];
        replacements
            .entry(target.export)
            .or_default()
            .push(Replacement {
                span: target.layout.links.clone(),
                bytes: encode_links(&target.pin.linked_to),
            });
    }
    let result = if replacements.is_empty() {
        package.data.clone()
    } else {
        rewrite(package, replacements)?
    };

    let reloaded = Package::from_bytes(result.clone())?;
    let decoded = self::pins(&reloaded, &graph)?;
    for index in changed_defaults.union(&changed_links) {
        let expected = &pins[*index];
        let actual = decoded
            .iter()
            .find(|row| row.export == expected.export && row.pin.id == expected.pin.id);
        if !actual.is_some_and(|row| {
            row.pin.default_value == expected.pin.default_value
                && row.pin.linked_to == expected.pin.linked_to
        }) {
            return invalid("serialized patch failed its read-back check");
        }
    }
    Ok(result)
}

fn encode_fstring(value: &str) -> Result<Vec<u8>> {
    if value.is_empty() {
        return Ok(0i32.to_le_bytes().to_vec());
    }
    let mut bytes = vec![0; 4];
    let len = if value.is_ascii() {
        bytes.extend(value.as_bytes());
        bytes.push(0);
        i32::try_from(bytes.len() - 4)
    } else {
        for unit in value.encode_utf16().chain([0]) {
            bytes.extend(unit.to_le_bytes());
        }
        i32::try_from((bytes.len() - 4) / 2).map(|units| -units)
    }
    .map_err(|_| {
        crate::errors::ParseError::Invalid("pin literal is too long for FString".into())
    })?;
    bytes[..4].copy_from_slice(&len.to_le_bytes());
    Ok(bytes)
}

fn encode_links(links: &[PinRef]) -> Vec<u8> {
    let mut bytes = (links.len() as i32).to_le_bytes().to_vec();
    for link in links {
        bytes.extend(0u32.to_le_bytes()); // non-null pin reference
        bytes.extend(link.node.to_le_bytes());
        bytes.extend(link.pin.0);
    }
    bytes
}

struct Replacement {
    span: Range<usize>,
    bytes: Vec<u8>,
}

fn rewrite(package: &Package, changes: BTreeMap<usize, Vec<Replacement>>) -> Result<Vec<u8>> {
    let summary = &package.summary;
    if !(ue5::PACKAGE_SAVED_HASH..=ue5::LATEST).contains(&package.ue5())
        || package.ue4() < ue4::EXPORTMAP_64BIT_SERIALSIZES
        || summary.unversioned
        || package.uses_unversioned_properties()
        || package.is_filter_editor_only()
        || summary.package_flags & PKG_COOKED != 0
    {
        return invalid("editing requires a versioned UE5 editor package with a saved hash");
    }
    let end = package
        .exports
        .iter()
        .map(|e| (e.serial_offset + e.serial_size) as usize)
        .max()
        .unwrap_or(0);
    let header = summary.total_header_size as usize;
    let offsets = &package.summary_offsets;
    if end < header
        || offsets.bulk_start + 8 > header
        || offsets
            .payload_toc
            .is_some_and(|offset| offset + 8 > header)
        || offsets.saved_hash.is_none_or(|offset| offset + 20 > header)
    {
        return invalid("invalid editor package header extent");
    }
    let mut ranges: Vec<_> = package
        .exports
        .iter()
        .filter(|export| export.serial_size != 0)
        .map(|export| export.serial_offset..export.serial_offset + export.serial_size)
        .collect();
    ranges.sort_by_key(|range| range.start);
    if ranges.windows(2).any(|pair| pair[0].end > pair[1].start) {
        return invalid("package contains overlapping export payloads");
    }
    let tail = &package.data[end..];
    let tag = PACKAGE_FILE_TAG.to_le_bytes();
    let mut empty_trailer = tag.to_vec();
    empty_trailer.extend(0xD1C43B2E80A5F697u64.to_le_bytes());
    empty_trailer.extend(2u32.to_le_bytes());
    empty_trailer.extend(28u32.to_le_bytes());
    empty_trailer.extend([0; 12]); // payload byte length and lookup entry count
    empty_trailer.extend(0x29BFCA045138DE76u64.to_le_bytes());
    empty_trailer.extend(48u64.to_le_bytes());
    empty_trailer.extend(tag);
    let has_trailer = tail == empty_trailer && summary.payload_toc_offset == end as i64 + 4;
    if summary.bulk_data_start_offset != end as i64
        || summary.data_resource_offset > 0
        || !(has_trailer || tail == tag && summary.payload_toc_offset <= 0)
    {
        return invalid(
            "editing requires a single-file Blueprint without bulk payloads or data resources",
        );
    }

    let mut out = package.data[..end].to_vec();
    for (index, mut edits) in changes {
        let export = &package.exports[index];
        let first = export.serial_offset as usize;
        let last = first + export.serial_size as usize;
        let slot = package.export_serial_offsets[index];
        if first < summary.total_header_size as usize
            || slot + 16 > summary.total_header_size as usize
        {
            return invalid(
                "the export or its table entry is outside the expected package section",
            );
        }
        edits.sort_by_key(|edit| edit.span.start);
        let mut cursor = first;
        let mut data = Vec::new();
        for edit in edits {
            if edit.span.start < cursor
                || edit.span.end > last
                || edit.span.start < first + export.script_serialization_end_offset.max(0) as usize
            {
                return invalid("pin edit is outside the native portion of its export");
            }
            data.extend(&package.data[cursor..edit.span.start]);
            data.extend(edit.bytes);
            cursor = edit.span.end;
        }
        data.extend(&package.data[cursor..last]);
        if data.len() == last - first {
            out[first..last].copy_from_slice(&data);
        } else {
            // Moving selected graph node exports keeps every other export's file offset stable.
            let offset = out.len() as i64;
            out[slot..slot + 8].copy_from_slice(&(data.len() as i64).to_le_bytes());
            out[slot + 8..slot + 16].copy_from_slice(&offset.to_le_bytes());
            out.extend(data);
        }
    }

    let new_end = out.len() as i64;
    let bulk = package.summary_offsets.bulk_start;
    out[bulk..bulk + 8].copy_from_slice(&new_end.to_le_bytes());
    if has_trailer {
        let toc = package.summary_offsets.payload_toc.unwrap();
        out[toc..toc + 8].copy_from_slice(&(new_end + 4).to_le_bytes());
    }
    out.extend(tail);
    let hash_offset = package.summary_offsets.saved_hash.unwrap();
    let hash_end = if has_trailer {
        new_end as usize + 4
    } else {
        out.len()
    };
    out[hash_offset..hash_offset + 20].fill(0);
    let hash = blake3::hash(&out[..hash_end]);
    out[hash_offset..hash_offset + 20].copy_from_slice(&hash.as_bytes()[..20]);
    Ok(out)
}
