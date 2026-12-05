use std::collections::{BTreeMap, BTreeSet};

use rust_uasset::edit::KnownNode;
use serde::{Deserialize, Serialize};

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;
type Wire<'a> = (&'a str, &'a str);
type PinRef = (String, String);
const MAX_SUMMARY_NODES: usize = 60;

#[derive(Deserialize)]
struct Snapshot {
    graph: String,
    default_type: String,
    nodes: BTreeMap<String, (Vec<InputRow>, Vec<OutputRow>)>,
    #[serde(default)]
    input_links: BTreeMap<String, Vec<String>>,
    #[serde(default)]
    refs: BTreeMap<String, PinRef>,
    #[serde(default)]
    titles: BTreeMap<String, String>,
    #[serde(default)]
    types: BTreeMap<String, String>,
}

#[derive(Deserialize)]
struct InputRow(
    String,
    #[serde(default)] Option<String>,
    #[serde(default)] Option<String>,
);

#[derive(Deserialize)]
#[serde(untagged)]
enum OutputRow {
    TypedLinks((String, String, Vec<String>)),
    Typed((String, String)),
    ExecLinks((String, Vec<String>)),
    Exec((String,)),
}

#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Serialize)]
#[serde(rename_all = "lowercase")]
enum Direction {
    In,
    Out,
}

impl Direction {
    fn wire<'a>(self, pin: &'a str, peer: &'a str) -> Wire<'a> {
        match self {
            Self::In => (peer, pin),
            Self::Out => (pin, peer),
        }
    }
}

#[derive(PartialEq, Serialize)]
struct PinShape {
    node: String,
    pin: String,
    direction: Direction,
    category: String,
}

struct Pin {
    shape: PinShape,
    literal: Option<String>,
    links: Vec<String>,
}

#[derive(Default)]
struct Graph {
    pins: BTreeMap<String, Pin>,
    refs: BTreeMap<String, PinRef>,
    titles: BTreeMap<String, String>,
    types: BTreeMap<String, String>,
}

impl Graph {
    fn read(json: &str, graph: &str) -> Result<Self> {
        Self::read_with_defaults(json, graph, false)
    }

    fn read_with_defaults(json: &str, graph: &str, saved_defaults: bool) -> Result<Self> {
        let snapshot: Snapshot = serde_json::from_str(json)?;
        if snapshot.graph != graph {
            return Err("pin snapshot belongs to a different graph".into());
        }
        let mut pins = BTreeMap::new();
        let mut inbound = BTreeMap::<String, Vec<String>>::new();
        for (node, (inputs, outputs)) in snapshot.nodes {
            for InputRow(label, category, literal) in inputs {
                let category = category.unwrap_or_else(|| snapshot.default_type.clone());
                let literal = Some(literal.unwrap_or_default());
                insert_pin(
                    &mut pins,
                    &node,
                    &label,
                    Direction::In,
                    category,
                    literal,
                    Vec::new(),
                )?;
            }
            for output in outputs {
                let (label, category, links) = match output {
                    OutputRow::TypedLinks(row) => row,
                    OutputRow::Typed((label, category)) => (label, category, Vec::new()),
                    OutputRow::ExecLinks((label, links)) => {
                        (label, snapshot.default_type.clone(), links)
                    }
                    OutputRow::Exec((label,)) => (label, snapshot.default_type.clone(), Vec::new()),
                };
                let source = insert_pin(
                    &mut pins,
                    &node,
                    &label,
                    Direction::Out,
                    category,
                    None,
                    links,
                )?;
                for target in &pins[source].links {
                    inbound
                        .entry(target.clone())
                        .or_default()
                        .push(source.to_owned());
                }
            }
        }
        let mut overrides = snapshot.input_links;
        for (id, pin) in &mut pins {
            if pin.shape.direction == Direction::In {
                pin.links = overrides
                    .remove(id)
                    .or_else(|| inbound.remove(id))
                    .unwrap_or_default();
                if !saved_defaults && !pin.links.is_empty() {
                    pin.literal = None;
                }
            }
        }
        Ok(Self {
            pins,
            refs: snapshot.refs,
            titles: snapshot.titles,
            types: snapshot.types,
        })
    }

    fn wires(&self) -> BTreeSet<Wire<'_>> {
        self.pins
            .iter()
            .flat_map(|(id, pin)| {
                pin.links
                    .iter()
                    .map(|peer| pin.shape.direction.wire(id, peer))
            })
            .collect()
    }

    fn summary(
        &self,
        known: &[KnownNode],
        ids: Option<&BTreeMap<String, String>>,
        limit: usize,
    ) -> GraphSummary {
        let identify = |name: &str| {
            ids.and_then(|map| map.get(name))
                .cloned()
                .unwrap_or_else(|| name.to_owned())
        };
        let names: BTreeSet<_> = self
            .pins
            .values()
            .map(|pin| pin.shape.node.as_str())
            .chain(known.iter().map(KnownNode::name))
            .collect();
        let mut ordered: Vec<_> = names.into_iter().collect();
        ordered.sort_by_key(|name| {
            !matches!(
                node_type(name),
                "Event" | "CustomEvent" | "FunctionEntry" | "Tunnel"
            )
        });
        let omitted = ordered.len().saturating_sub(limit);
        let mut nodes: BTreeMap<_, _> = ordered
            .into_iter()
            .take(limit)
            .map(|name| {
                (
                    name.to_owned(),
                    NodeSummary {
                        kind: node_type(name).to_owned(),
                        title: self.titles.get(name).cloned(),
                        ..NodeSummary::default()
                    },
                )
            })
            .collect();
        let shown: BTreeSet<_> = nodes.keys().cloned().collect();
        for (id, pin) in &self.pins {
            let Some(node) = nodes.get_mut(&pin.shape.node) else {
                continue;
            };
            if let Some(value) = pin.literal.as_ref().filter(|value| !value.is_empty()) {
                node.values.insert(pin.shape.pin.clone(), value.clone());
            }
            let targets: Vec<_> = pin
                .links
                .iter()
                .filter_map(|peer_id| {
                    if let Some(peer) = self.pins.get(peer_id) {
                        // Outgoing lines already describe reciprocal edges between visible nodes.
                        if pin.shape.direction == Direction::In
                            && peer.shape.direction == Direction::Out
                            && shown.contains(&peer.shape.node)
                            && peer.links.contains(id)
                        {
                            return None;
                        }
                        return Some(format!("{}.{}", identify(&peer.shape.node), peer.shape.pin));
                    }
                    Some(self.refs.get(peer_id).map_or_else(
                        || "?".to_owned(),
                        |(node, pin)| format!("{}.{pin}", identify(node)),
                    ))
                })
                .collect();
            if !targets.is_empty() {
                let direction = match pin.shape.direction {
                    Direction::In => "in",
                    Direction::Out => "out",
                };
                let arrow = if pin.shape.direction == Direction::In {
                    "<-"
                } else {
                    "->"
                };
                node.pins.push(format!(
                    "{direction} {} {arrow} {}",
                    pin.shape.pin,
                    targets.join(", ")
                ));
            }
        }
        for node in nodes.values_mut() {
            node.pins.sort();
        }
        let nodes = if ids.is_some() {
            nodes
                .into_iter()
                .map(|(name, node)| (identify(&name), node))
                .collect()
        } else {
            nodes
        };
        GraphSummary { nodes, omitted }
    }
}

fn node_type(name: &str) -> &str {
    let name = name.strip_prefix("K2Node_").unwrap_or(name);
    name.rsplit_once('_')
        .filter(|(_, suffix)| {
            !suffix.is_empty() && suffix.bytes().all(|byte| byte.is_ascii_digit())
        })
        .map_or(name, |(kind, _)| kind)
}

#[derive(Default, PartialEq, Serialize, Deserialize)]
#[serde(default)]
struct NodeSummary {
    #[serde(rename = "type")]
    kind: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    title: Option<String>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    values: BTreeMap<String, String>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    pins: Vec<String>,
}

#[derive(PartialEq, Deserialize)]
struct GraphSummary {
    nodes: BTreeMap<String, NodeSummary>,
    #[serde(default)]
    omitted: usize,
}

#[derive(Serialize)]
struct SummaryDelta<'a> {
    graph: &'a str,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    nodes: BTreeMap<&'a str, &'a NodeSummary>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    removed: Vec<&'a str>,
    #[serde(skip_serializing_if = "Option::is_none")]
    omitted: Option<usize>,
}

pub fn summary(graph: &str, current: &str, nodes: &[KnownNode]) -> Result<String> {
    serialize_summary(
        graph,
        Graph::read(current, graph)?.summary(nodes, None, MAX_SUMMARY_NODES),
    )
}

pub fn canonical_summary(
    graph: &str,
    current: Option<&str>,
    nodes: &[KnownNode],
    ids: &BTreeMap<String, String>,
    titles: BTreeMap<String, String>,
    projection: Option<&str>,
) -> Result<String> {
    let mut snapshot = current
        .map(|json| Graph::read(json, graph))
        .transpose()?
        .unwrap_or_default();
    snapshot.titles.extend(titles);
    let output = serialize_summary(graph, snapshot.summary(nodes, Some(ids), MAX_SUMMARY_NODES))?;
    if let Some(fields) = projection {
        let mut output: serde_json::Map<String, serde_json::Value> = serde_json::from_str(&output)?;
        output.insert("fields".into(), fields.into());
        return Ok(serde_json::to_string(&output)?);
    }
    Ok(output)
}

fn serialize_summary(graph: &str, current: GraphSummary) -> Result<String> {
    let mut snapshot = serde_json::json!({ "graph": graph, "nodes": current.nodes });
    if current.omitted != 0 {
        snapshot["omitted"] = current.omitted.into();
    }
    Ok(snapshot.to_string())
}

pub fn between_summaries(
    graph: &str,
    previous: (&str, &[KnownNode]),
    current: (&str, &[KnownNode]),
) -> Result<String> {
    let previous = Graph::read(previous.0, graph)?.summary(previous.1, None, MAX_SUMMARY_NODES);
    let current = Graph::read(current.0, graph)?.summary(current.1, None, MAX_SUMMARY_NODES);
    diff_summaries(graph, previous, current)
}

pub fn between_canonical_summaries(graph: &str, previous: &str, current: &str) -> Result<String> {
    diff_summaries(
        graph,
        serde_json::from_str(previous)?,
        serde_json::from_str(current)?,
    )
}

fn diff_summaries(graph: &str, previous: GraphSummary, current: GraphSummary) -> Result<String> {
    if previous == current {
        return Ok(unchanged(graph));
    }
    Ok(serde_json::to_string(&SummaryDelta {
        graph,
        nodes: current
            .nodes
            .iter()
            .filter(|(id, node)| previous.nodes.get(*id) != Some(*node))
            .map(|(id, node)| (id.as_str(), node))
            .collect(),
        removed: previous
            .nodes
            .keys()
            .filter(|id| !current.nodes.contains_key(*id))
            .map(String::as_str)
            .collect(),
        omitted: (previous.omitted != current.omitted).then_some(current.omitted),
    })?)
}

fn insert_pin<'a>(
    pins: &mut BTreeMap<String, Pin>,
    node: &str,
    label: &'a str,
    direction: Direction,
    category: String,
    literal: Option<String>,
    links: Vec<String>,
) -> Result<&'a str> {
    let (id, pin) = label
        .split_once('.')
        .ok_or("invalid pin label in snapshot")?;
    let row = Pin {
        shape: PinShape {
            node: node.to_owned(),
            pin: pin.to_owned(),
            direction,
            category,
        },
        literal,
        links,
    };
    if pins.insert(id.to_owned(), row).is_some() {
        return Err(format!("ambiguous pin {id} in snapshot").into());
    }
    Ok(id)
}

#[derive(Default, Serialize)]
struct Delta<'a> {
    graph: &'a str,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    defaults: BTreeMap<&'a str, &'a str>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    connect: Vec<Wire<'a>>,
    #[serde(skip_serializing_if = "BTreeSet::is_empty")]
    disconnect: BTreeSet<Wire<'a>>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    pins: BTreeMap<&'a str, &'a PinShape>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    removed_pins: Vec<&'a str>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    pin_links: BTreeMap<&'a str, &'a [String]>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    refs: BTreeMap<&'a str, &'a PinRef>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    removed_refs: Vec<&'a str>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    removed_nodes: Vec<&'a str>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    titles: BTreeMap<&'a str, Option<&'a str>>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    types: BTreeMap<&'a str, Option<&'a str>>,
}

pub fn unchanged(graph: &str) -> String {
    serde_json::json!({"graph": graph, "unchanged": true}).to_string()
}

pub fn between(
    graph: &str,
    previous: &str,
    current: &str,
    removed_nodes: &[String],
) -> Result<String> {
    let previous = Graph::read(previous, graph)?;
    let current = Graph::read(current, graph)?;
    let mut delta = pin_changes(graph, &previous, &current);
    delta.removed_nodes = removed_nodes.iter().map(String::as_str).collect();
    let result = serde_json::to_value(delta)?;
    if result.as_object().unwrap().len() == 1 {
        return Ok(unchanged(graph));
    }
    Ok(result.to_string())
}

fn pin_changes<'a>(graph: &'a str, previous: &'a Graph, current: &'a Graph) -> Delta<'a> {
    let prior_wires = previous.wires();
    let current_wires = current.wires();
    let mut delta = Delta {
        graph,
        connect: current_wires.difference(&prior_wires).copied().collect(),
        disconnect: prior_wires.difference(&current_wires).copied().collect(),
        ..Delta::default()
    };
    let mut new_peers = BTreeMap::<_, Vec<_>>::new();
    for &(source, target) in &delta.connect {
        new_peers
            .entry((Direction::Out, source))
            .or_default()
            .push(target);
        new_peers
            .entry((Direction::In, target))
            .or_default()
            .push(source);
    }
    for (id, pin) in &current.pins {
        let old = previous.pins.get(id);
        if old.is_none_or(|old| old.shape != pin.shape) {
            delta.pins.insert(id, &pin.shape);
        }
        if let Some(new) = pin.literal.as_deref() {
            // Connecting an input hides its literal. Re-expose it on disconnect when nonempty.
            if old
                .and_then(|pin| pin.literal.as_deref())
                .unwrap_or_default()
                != new
            {
                delta.defaults.insert(id, new);
            }
        }
        let direction = pin.shape.direction;
        let remaining = old
            .filter(|old| old.shape.direction == direction)
            .into_iter()
            .flat_map(|old| &old.links)
            .map(String::as_str)
            .filter(|peer| !delta.disconnect.contains(&direction.wire(id, peer)));
        let added = new_peers
            .get(&(direction, id))
            .into_iter()
            .flatten()
            .copied();
        // A per-pin override preserves order and one-sided links when the wire delta alone cannot.
        if remaining
            .chain(added)
            .ne(pin.links.iter().map(String::as_str))
        {
            delta.pin_links.insert(id, &pin.links);
        }
    }
    delta.removed_pins = previous
        .pins
        .keys()
        .filter(|id| !current.pins.contains_key(*id))
        .map(String::as_str)
        .collect();
    for (id, reference) in &current.refs {
        if previous.refs.get(id) != Some(reference) {
            delta.refs.insert(id, reference);
        }
    }
    delta.removed_refs = previous
        .refs
        .keys()
        .filter(|id| !current.refs.contains_key(*id))
        .map(String::as_str)
        .collect();
    delta.titles = metadata_delta(&previous.titles, &current.titles);
    delta.types = metadata_delta(&previous.types, &current.types);

    delta
}

#[derive(Serialize, Deserialize)]
pub struct SavedDiffSnapshot {
    pub pins: String,
    pub nodes: Vec<KnownNode>,
    pub ids: BTreeMap<String, String>,
    pub titles: BTreeMap<String, String>,
}

impl SavedDiffSnapshot {
    fn node_id<'a>(&'a self, node: &'a str) -> &'a str {
        self.ids.get(node).map_or(node, String::as_str)
    }

    fn address(&self, node: &str, pin: &str) -> String {
        let node = self.node_id(node);
        if pin.contains(['\\', ':']) {
            return format!("{node}.{}", pin.replace('\\', "\\\\").replace(':', "\\:"));
        }
        format!("{node}.{pin}")
    }
}

#[derive(Default)]
struct AddressConflicts {
    spelling: BTreeMap<String, String>,
    names: BTreeSet<String>,
    same_direction: BTreeSet<(String, Direction)>,
}

impl AddressConflicts {
    fn include(&mut self, snapshot: &SavedDiffSnapshot, graph: &Graph) {
        let mut names = BTreeSet::new();
        let mut directions = BTreeSet::new();
        for pin in graph.pins.values() {
            let address = snapshot.address(&pin.shape.node, &pin.shape.pin);
            let name = address.to_lowercase();
            self.spelling.insert(name.clone(), address);
            if !names.insert(name.clone()) {
                self.names.insert(name.clone());
            }
            let key = (name, pin.shape.direction);
            if !directions.insert(key.clone()) {
                self.same_direction.insert(key);
            }
        }
        for (node, pin) in graph.refs.values() {
            let address = snapshot.address(node, pin);
            self.spelling.insert(address.to_lowercase(), address);
        }
    }

    fn normalize(&self, snapshot: &SavedDiffSnapshot, graph: &Graph) -> Graph {
        let addresses: BTreeMap<_, _> = graph
            .pins
            .iter()
            .map(|(id, pin)| {
                let key = snapshot
                    .address(&pin.shape.node, &pin.shape.pin)
                    .to_lowercase();
                let mut address = self.spelling[&key].clone();
                if self.names.contains(&key) {
                    let duplicate = self.same_direction.contains(&(key, pin.shape.direction));
                    address.push_str(match pin.shape.direction {
                        Direction::In => ":in",
                        Direction::Out => ":out",
                    });
                    if duplicate {
                        address.push(':');
                        address.push_str(id);
                    }
                }
                (id.as_str(), address)
            })
            .collect();
        let pins = graph
            .pins
            .iter()
            .map(|(id, pin)| {
                let links = pin
                    .links
                    .iter()
                    .map(|peer| {
                        if let Some(address) = addresses.get(peer.as_str()) {
                            return address.clone();
                        }
                        graph.refs.get(peer).map_or_else(
                            || peer.clone(),
                            |(node, pin)| {
                                self.spelling[&snapshot.address(node, pin).to_lowercase()].clone()
                            },
                        )
                    })
                    .collect();
                let category = match graph.types.get(id) {
                    Some(ty) if ty != &pin.shape.category => format!("{}:{ty}", pin.shape.category),
                    _ => pin.shape.category.clone(),
                };
                let address = &addresses[id.as_str()];
                let (node, name) = address.split_once('.').expect("canonical pin address");
                (
                    address.clone(),
                    Pin {
                        shape: PinShape {
                            node: node.into(),
                            pin: name.into(),
                            direction: pin.shape.direction,
                            category,
                        },
                        literal: pin.literal.clone(),
                        links,
                    },
                )
            })
            .collect();
        Graph {
            pins,
            ..Graph::default()
        }
    }
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct SavedPinDelta<'a> {
    graph: &'a str,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    defaults: BTreeMap<&'a str, &'a str>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    pins: BTreeMap<&'a str, (Direction, &'a str)>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    removed_pins: Vec<&'a str>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    connect: Vec<Wire<'a>>,
    #[serde(skip_serializing_if = "BTreeSet::is_empty")]
    disconnect: BTreeSet<Wire<'a>>,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    pin_links: BTreeMap<&'a str, &'a [String]>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    added_nodes: Vec<&'a str>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    removed_nodes: Vec<&'a str>,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct SavedNode<'a> {
    #[serde(flatten)]
    summary: &'a NodeSummary,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    pin_types: BTreeMap<&'a str, (Direction, &'a str)>,
}

#[derive(Serialize)]
struct SavedNodeDelta<'a> {
    graph: &'a str,
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    nodes: BTreeMap<&'a str, SavedNode<'a>>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    removed: Vec<&'a str>,
}

pub fn compare_saved(
    graph: &str,
    previous: &SavedDiffSnapshot,
    current: &SavedDiffSnapshot,
    full_nodes: bool,
) -> Result<Option<serde_json::Value>> {
    if previous.pins == current.pins
        && previous.ids == current.ids
        && (!full_nodes || previous.titles == current.titles)
    {
        return Ok(None);
    }
    let mut before = Graph::read_with_defaults(&previous.pins, graph, true)?;
    let mut after = Graph::read_with_defaults(&current.pins, graph, true)?;
    let mut conflicts = AddressConflicts::default();
    conflicts.include(previous, &before);
    conflicts.include(current, &after);
    let prior = conflicts.normalize(previous, &before);
    let new = conflicts.normalize(current, &after);
    let delta = pin_changes(graph, &prior, &new);
    let prior_nodes: BTreeSet<_> = previous.ids.values().map(String::as_str).collect();
    let new_nodes: BTreeSet<_> = current.ids.values().map(String::as_str).collect();
    if full_nodes {
        before.titles.extend(previous.titles.clone());
        after.titles.extend(current.titles.clone());
        let previous = before.summary(&previous.nodes, Some(&previous.ids), usize::MAX);
        let current = after.summary(&current.nodes, Some(&current.ids), usize::MAX);
        let affected: BTreeSet<_> = delta
            .defaults
            .keys()
            .chain(delta.pins.keys())
            .chain(delta.pin_links.keys())
            .copied()
            .chain(delta.removed_pins.iter().copied())
            .chain(
                delta
                    .connect
                    .iter()
                    .chain(&delta.disconnect)
                    .flat_map(|(from, to)| [*from, *to]),
            )
            .filter_map(|id| new.pins.get(id).or_else(|| prior.pins.get(id)))
            .map(|pin| pin.shape.node.as_str())
            .collect();
        let mut nodes: BTreeMap<_, _> = current
            .nodes
            .iter()
            .filter(|(id, node)| {
                previous.nodes.get(*id) != Some(*node) || affected.contains(id.as_str())
            })
            .map(|(id, node)| {
                (
                    id.as_str(),
                    SavedNode {
                        summary: node,
                        pin_types: BTreeMap::new(),
                    },
                )
            })
            .collect();
        for (address, pin) in &new.pins {
            if let Some(node) = nodes.get_mut(pin.shape.node.as_str()) {
                let name = &address[pin.shape.node.len() + 1..];
                node.pin_types
                    .insert(name, (pin.shape.direction, &pin.shape.category));
            }
        }
        let report = SavedNodeDelta {
            graph,
            nodes,
            removed: prior_nodes.difference(&new_nodes).copied().collect(),
        };
        let changed = !report.nodes.is_empty() || !report.removed.is_empty();
        return changed
            .then(|| serde_json::to_value(report))
            .transpose()
            .map_err(Into::into);
    }
    let report = serde_json::to_value(SavedPinDelta {
        graph,
        defaults: delta.defaults,
        pins: delta
            .pins
            .into_iter()
            .map(|(id, shape)| (id, (shape.direction, shape.category.as_str())))
            .collect(),
        removed_pins: delta.removed_pins,
        connect: delta.connect,
        disconnect: delta.disconnect,
        pin_links: delta.pin_links,
        added_nodes: new_nodes.difference(&prior_nodes).copied().collect(),
        removed_nodes: prior_nodes.difference(&new_nodes).copied().collect(),
    })?;
    Ok((report.as_object().is_some_and(|fields| fields.len() > 1)).then_some(report))
}

fn metadata_delta<'a>(
    before: &'a BTreeMap<String, String>,
    after: &'a BTreeMap<String, String>,
) -> BTreeMap<&'a str, Option<&'a str>> {
    before
        .keys()
        .chain(after.keys())
        .filter_map(|key| {
            let current = after.get(key);
            (before.get(key) != current).then(|| (key.as_str(), current.map(String::as_str)))
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn saved(nodes: serde_json::Value) -> SavedDiffSnapshot {
        let ids = nodes
            .as_object()
            .unwrap()
            .keys()
            .map(|name| (name.clone(), name.clone()))
            .collect();
        SavedDiffSnapshot {
            pins: json!({"graph":"LargeGraph", "default_type":"exec", "nodes":nodes}).to_string(),
            nodes: Vec::new(),
            ids,
            titles: BTreeMap::new(),
        }
    }

    #[test]
    fn complete_diff_reports_a_changed_node_beyond_the_summary_limit() {
        let graph = "LargeGraph";
        let snapshot = |last_value| {
            let nodes = (0..=MAX_SUMMARY_NODES)
                .map(|index| {
                    let value = if index == MAX_SUMMARY_NODES {
                        last_value
                    } else {
                        "same"
                    };
                    (
                        format!("K2Node_CallFunction_{index:03}"),
                        json!([[[format!("@{index}.Value"), "string", value]], []]),
                    )
                })
                .collect::<serde_json::Map<String, serde_json::Value>>();
            saved(nodes.into())
        };
        let before = snapshot("old");
        let after = snapshot("new");
        assert_eq!(
            summary(graph, &before.pins, &[]).unwrap(),
            summary(graph, &after.pins, &[]).unwrap()
        );
        let delta = compare_saved(graph, &before, &after, false)
            .unwrap()
            .unwrap();
        assert_eq!(
            delta,
            json!({"graph":graph,"defaults":{"K2Node_CallFunction_060.Value":"new"}})
        );
        let delta = compare_saved(graph, &before, &after, true)
            .unwrap()
            .unwrap();
        assert_eq!(
            delta["nodes"]["K2Node_CallFunction_060"]["values"]["Value"],
            "new"
        );
        assert!(delta.get("omitted").is_none());
    }

    #[test]
    fn saved_diff_only_sends_changed_pin_fields_and_normalizes_regenerated_ids() {
        let before = saved(json!({
            "Call": [[["@a.Value","string","old"], ["@b.Keep","bool","true"],
                        ["@c.Unwired","name"], ["@d.Remove","string"]], [["@e.then", ["@f"]]]],
            "A": [[["@f.execute"]], []],
            "B": [[["@g.execute"]], []],
        }));
        let after = saved(json!({
            "Call": [[["@n.Value","string","new"], ["@o.keep","bool","true"],
                        ["@p.Unwired","float"], ["@q.Add","int"]], [["@r.Then", ["@t"]]]],
            "A": [[["@s.execute"]], []],
            "B": [[["@t.execute"]], []],
        }));
        let compact = compare_saved("LargeGraph", &before, &after, false)
            .unwrap()
            .unwrap();
        assert_eq!(
            compact,
            json!({
                "graph":"LargeGraph",
                "defaults":{"Call.Value":"new"},
                "pins":{"Call.Add":["in","int"],"Call.Unwired":["in","float"]},
                "removedPins":["Call.Remove"],
                "connect":[["Call.Then","B.execute"]],
                "disconnect":[["Call.Then","A.execute"]]
            })
        );
        let full = compare_saved("LargeGraph", &before, &after, true)
            .unwrap()
            .unwrap();
        assert_eq!(
            full["nodes"]["Call"]["values"],
            json!({"keep":"true","Value":"new"})
        );
        assert_eq!(
            full["nodes"]["Call"]["pins"],
            json!(["out Then -> B.execute"])
        );
        assert_eq!(
            full["nodes"]["Call"]["pinTypes"]["Unwired"],
            json!(["in", "float"])
        );
        assert!(
            compare_saved("LargeGraph", &before, &before, false)
                .unwrap()
                .is_none()
        );
    }

    #[test]
    fn saved_diff_distinguishes_duplicate_addresses_and_ignores_title_only_changes() {
        let before = saved(json!({"Node":[[["@i.pin","string","old"]],[["@o.pin"]]]}));
        let mut after = saved(json!({"Node":[[["@I.pin","string","new"]],[["@O.pin"]]]}));
        let delta = compare_saved("LargeGraph", &before, &after, false)
            .unwrap()
            .unwrap();
        assert_eq!(
            delta,
            json!({"graph":"LargeGraph","defaults":{"Node.pin:in":"new"}})
        );
        after.pins.clone_from(&before.pins);
        after.titles.insert("Node".into(), "Edited title".into());
        assert!(
            compare_saved("LargeGraph", &before, &after, false)
                .unwrap()
                .is_none()
        );
        assert_eq!(
            compare_saved("LargeGraph", &before, &after, true)
                .unwrap()
                .unwrap()["nodes"]["Node"]["title"],
            "Edited title"
        );
    }

    #[test]
    fn case_only_pin_names_preserve_wires() {
        let before = saved(json!({
            "A":[[],[["@a.Then", ["@b"]]]],
            "B":[[["@b.Execute"]],[]]
        }));
        let after = saved(json!({
            "A":[[],[["@A.then", ["@B"]]]],
            "B":[[["@B.execute"]],[]]
        }));
        assert!(
            compare_saved("LargeGraph", &before, &after, false)
                .unwrap()
                .is_none()
        );
    }

    #[test]
    fn summary_resolves_links_and_removes_patch_addresses() {
        let before = json!({
            "graph":"EventGraph", "default_type":"exec",
            "nodes": {
                "K2Node_Event_0": [[], [["@a.then", ["@b", "@other"]]]],
                "K2Node_CallFunction_0": [[["@b.execute"], ["@c.InString","string","before"]], []],
            },
            "refs":{"@other":["External","execute"]},
        })
        .to_string();
        let result = summary("EventGraph", &before, &[]).unwrap();
        assert!(!result.contains('@'));
        let view: serde_json::Value = serde_json::from_str(&result).unwrap();
        assert_eq!(
            view["nodes"]["K2Node_Event_0"]["pins"],
            json!(["out then -> K2Node_CallFunction_0.execute, External.execute"])
        );
        assert!(view["nodes"]["K2Node_CallFunction_0"].get("pins").is_none());
        assert_eq!(
            view["nodes"]["K2Node_CallFunction_0"]["values"]["InString"],
            "before"
        );
        let after = json!({
            "graph":"EventGraph", "default_type":"exec",
            "nodes": {"K2Node_CallFunction_0": [[["@c.InString","string","after"]], []]},
        })
        .to_string();
        let delta: serde_json::Value = serde_json::from_str(
            &between_summaries("EventGraph", (&before, &[]), (&after, &[])).unwrap(),
        )
        .unwrap();
        assert_eq!(delta["removed"], json!(["K2Node_Event_0"]));
        assert_eq!(
            delta["nodes"]["K2Node_CallFunction_0"]["values"]["InString"],
            "after"
        );
    }

    #[test]
    fn summary_preserves_a_known_event_without_visible_pins() {
        let empty = r#"{"graph":"EventGraph","default_type":"exec","nodes":{}}"#;
        let known: Vec<KnownNode> =
            serde_json::from_str(r#"[{"name":"K2Node_Event_1","guid":null}]"#).unwrap();
        let view: serde_json::Value =
            serde_json::from_str(&summary("EventGraph", empty, &known).unwrap()).unwrap();
        assert_eq!(view["nodes"]["K2Node_Event_1"]["type"], "Event");
        let delta: serde_json::Value = serde_json::from_str(
            &between_summaries("EventGraph", (empty, &known), (empty, &[])).unwrap(),
        )
        .unwrap();
        assert_eq!(delta["removed"], json!(["K2Node_Event_1"]));
    }

    #[test]
    fn reports_only_changed_literals_and_wires() {
        let before = json!({
            "graph":"EventGraph", "default_type":"exec",
            "nodes": {
                "Input": [[["@a.Enabled","bool","false"], ["@b.execute"]], []],
                "Output": [[], [["@c.then",["@b"]]]],
                "Other": [[["@d.execute"]], []]
            }
        });
        let after = json!({
            "graph":"EventGraph", "default_type":"exec",
            "nodes": {
                "Input": [[["@a.Enabled","bool","true"], ["@b.execute"]], []],
                "Output": [[], [["@c.then",["@d"]]]],
                "Other": [[["@d.execute"]], []]
            }
        });

        assert_eq!(
            serde_json::from_str::<serde_json::Value>(
                &between("EventGraph", &before.to_string(), &after.to_string(), &[]).unwrap()
            )
            .unwrap(),
            json!({"graph":"EventGraph","defaults":{"@a":"true"},"connect":[["@c","@d"]],"disconnect":[["@c","@b"]]})
        );
    }

    #[test]
    fn preserves_link_order_and_asymmetry() {
        let before = json!({
            "graph":"EventGraph", "default_type":"exec",
            "nodes": {
                "Input": [[["@a.A","int"], ["@b.B","int"]], []],
                "Output": [[], [["@c.Value","int",["@a","@b"]]]]
            }
        });
        let after = json!({
            "graph":"EventGraph", "default_type":"exec",
            "nodes": {
                "Input": [[["@a.A","int"], ["@b.B","int","0"]], []],
                "Output": [[], [["@c.Value","int",["@b","@a"]]]]
            },
            "input_links":{"@b":[]}
        });

        assert_eq!(
            serde_json::from_str::<serde_json::Value>(
                &between("EventGraph", &before.to_string(), &after.to_string(), &[]).unwrap()
            )
            .unwrap(),
            json!({"graph":"EventGraph","defaults":{"@b":"0"},"pin_links":{"@b":[],"@c":["@b","@a"]}})
        );
    }
}
