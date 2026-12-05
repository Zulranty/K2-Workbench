use std::collections::BTreeMap;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};

use rust_uasset::{
    edit, guess_package_path, object,
    package::Package,
    render::{self, Options},
};
use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};

use super::commands::project_root;

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

#[derive(Serialize, Deserialize)]
struct Entry {
    #[serde(default)]
    schema: u8,
    fingerprint: String,
    value: Selection,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    history: Vec<Revision>,
}

#[derive(Serialize, Deserialize)]
struct Revision {
    fingerprint: String,
    value: Selection,
}

#[derive(Serialize, Deserialize)]
struct Selection {
    nodes: Vec<edit::KnownNode>,
    json: String,
}

const SCHEMA: u8 = 2;
const HISTORY_LIMIT: usize = 3;

#[derive(Clone, PartialEq, Eq)]
enum Scope {
    Graph,
    Find(String),
}

struct PinCache {
    path: PathBuf,
    _lock: fs::File,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum GraphOutput {
    Changes,
    Snapshot,
    Numbered,
    Summary,
    CanonicalSummary,
}

impl PinCache {
    fn open(
        asset: &Path,
        graph: &str,
        query: Option<&str>,
        view: &str,
    ) -> Result<Option<Self>> {
        let fallback = std::env::var_os("K2_UASSET_CACHE_DIR").map(PathBuf::from);
        let root = if view.starts_with("git-") {
            fallback.unwrap_or_else(|| std::env::temp_dir().join("K2Workbench/pins"))
        } else {
            let project = project_root(asset, false)?.map(|project| project.join("Saved/K2WorkbenchAsset/pins"));
            let Some(root) = project.or(fallback) else { return Ok(None); };
            root
        };
        fs::create_dir_all(&root)?;

        let mut hash = blake3::Hasher::new();
        hash.update(asset.as_os_str().as_encoded_bytes());
        hash.update(&[0]);
        hash.update(graph.as_bytes());
        if let Some(query) = query {
            hash.update(&[0]);
            hash.update(query.as_bytes());
        }
        let key = hash.finalize();
        let file = root.join(format!("{key}-{view}.json"));
        let lock = fs::OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .open(file.with_extension("lock"))?;
        fs2::FileExt::lock_exclusive(&lock)?;
        Ok(Some(Self {
            path: file,
            _lock: lock,
        }))
    }

    fn read(&self) -> Result<Option<Entry>> {
        match fs::read(&self.path) {
            Ok(bytes) => {
                let entry: Entry = serde_json::from_slice(&bytes)?;
                Ok((entry.schema == SCHEMA).then_some(entry))
            }
            Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(None),
            Err(error) => Err(error.into()),
        }
    }

    fn write(&self, entry: &Entry) -> Result<()> {
        let mut file = tempfile::NamedTempFile::new_in(self.path.parent().unwrap())?;
        serde_json::to_writer(&mut file, entry)?;
        file.persist(&self.path)?;
        Ok(())
    }
}

fn optional_cache(
    asset: &Path,
    graph: &str,
    query: Option<&str>,
    view: &str,
) -> Option<PinCache> {
    match PinCache::open(asset, graph, query, view) {
        Ok(cache) => cache,
        Err(error) => {
            eprintln!("Could not open pin cache: {error}");
            None
        }
    }
}

pub struct AssetRead<'a> {
    path: &'a Path,
    use_cache: bool,
    historical: bool,
    fingerprint: String,
    bytes: Option<Vec<u8>>,
    package: Option<Package>,
    graphs: BTreeMap<String, edit::GraphRead>,
}

impl<'a> AssetRead<'a> {
    pub fn open(path: &'a Path, use_cache: bool) -> Result<Self> {
        Ok(Self::from_bytes(path, fs::read(path)?, use_cache, false))
    }

    pub fn from_git(path: &'a Path, bytes: Vec<u8>) -> Self {
        Self::from_bytes(path, bytes, true, true)
    }

    fn from_bytes(path: &'a Path, bytes: Vec<u8>, use_cache: bool, historical: bool) -> Self {
        Self {
            path,
            use_cache,
            historical,
            fingerprint: blake3::hash(&bytes).to_hex().to_string(),
            bytes: Some(bytes),
            package: None,
            graphs: BTreeMap::new(),
        }
    }

    fn package(&mut self) -> Result<&Package> {
        if let Some(bytes) = self.bytes.take() {
            let mut package = Package::from_bytes(bytes)?;
            if package.package_path().is_empty() {
                package.path_hint = guess_package_path(self.path);
            }
            self.package = Some(package);
        }
        self.package
            .as_ref()
            .ok_or_else(|| "could not decode asset package".into())
    }

    fn graph(&mut self, name: &str) -> Result<(&Package, &edit::GraphRead)> {
        self.package()?;
        let package = self.package.as_ref().unwrap();
        let graph = match self.graphs.entry(name.into()) {
            std::collections::btree_map::Entry::Occupied(view) => view.into_mut(),
            std::collections::btree_map::Entry::Vacant(slot) => {
                slot.insert(edit::GraphRead::open(package, name)?)
            }
        };
        Ok((package, graph))
    }
}

fn matching_content<'a>(entry: &'a Entry, fingerprint: &str, historical: bool) -> Option<&'a Selection> {
    if entry.fingerprint == fingerprint {
        return Some(&entry.value);
    }
    if historical {
        return entry.history.iter().find(|saved| saved.fingerprint == fingerprint).map(|saved| &saved.value);
    }
    None
}

fn cached(cache: &Option<PinCache>) -> Option<Entry> {
    let cache = cache.as_ref()?;
    match cache.read() {
        Ok(entry) => entry,
        Err(error) => {
            eprintln!("Could not read pin cache: {error}");
            None
        }
    }
}

fn remember(cache: &Option<PinCache>, entry: &Entry) {
    if let Some(cache) = cache {
        if let Err(error) = cache.write(entry) {
            eprintln!("Could not update pin cache: {error}");
        }
    }
}

pub fn overview(asset: &mut AssetRead<'_>) -> Result<String> {
    let path = asset.path;
    let view = if asset.historical { "git-overview" } else { "overview" };
    let cache = asset
        .use_cache
        .then(|| optional_cache(path, "", None, view))
        .flatten();
    let fingerprint = asset.fingerprint.clone();
    let previous = cached(&cache);
    if let Some(value) = previous.as_ref().and_then(|entry| matching_content(entry, &fingerprint, asset.historical)) {
        return Ok(value.json.clone());
    }
    let package = asset.package()?;
    let blueprints = edit::blueprint_names(&package);
    if blueprints.is_empty() {
        let objects = object::read_all(package);
        return Ok(render::render(
            package,
            &objects,
            &Options {
                show_other_objects: false,
                ..Options::default()
            },
        ));
    }
    let json = serde_json::json!({
        "blueprints": blueprints,
        "graphs": edit::blueprint_graph_names(&package)?,
    })
    .to_string();
    let value = Selection {
        nodes: Vec::new(),
        json: json.clone(),
    };
    let history = if asset.historical { previous } else { None };
    remember_graph(&cache, history, fingerprint, value);
    Ok(json)
}

fn numbered_snapshot(graph: &edit::GraphRead, json: &str, base: &str) -> Result<String> {
    let mut view: Map<String, Value> = serde_json::from_str(json)?;
    let nodes = view
        .get_mut("nodes")
        .and_then(Value::as_object_mut)
        .ok_or("invalid compact snapshot nodes")?;
    if !nodes.is_empty() {
        let numbers = graph.numbers();
        let number_links = |value: &mut Value| {
            if let Some(links) = value.as_array_mut() {
                for id in links {
                    if let Some(number) = id.as_str().and_then(|id| numbers.get(id)) {
                        *id = Value::from(*number);
                    }
                }
            }
        };
        for node in nodes.values_mut() {
            let groups = node.as_array_mut().ok_or("invalid compact pin groups")?;
            for group in groups {
                let pins = group.as_array_mut().ok_or("invalid compact pin rows")?;
                for pin in pins {
                    let row = pin.as_array_mut().ok_or("invalid compact pin row")?;
                    let (id, name) = row
                        .first()
                        .and_then(Value::as_str)
                        .and_then(|label| label.split_once('.'))
                        .ok_or("invalid compact pin label")?;
                    if let Some(number) = numbers.get(id) {
                        row[0] = Value::String(format!("{number}.{name}"));
                    }
                    if let Some(last) = row.last_mut() {
                        number_links(last);
                    }
                }
            }
        }
        for field in ["input_links", "refs", "types"] {
            if let Some(entries) = view.get_mut(field).and_then(Value::as_object_mut) {
                *entries = std::mem::take(entries)
                    .into_iter()
                    .map(|(id, mut value)| {
                        if field == "input_links" {
                            number_links(&mut value);
                        }
                        (
                            numbers.get(&id).map_or(id, |number| number.to_string()),
                            value,
                        )
                    })
                    .collect();
            }
        }
    }
    view.insert("base".into(), Value::String(base.into()));
    Ok(serde_json::to_string(&view)?)
}

pub fn graph(
    asset: &mut AssetRead<'_>,
    graph: &str,
    query: Option<&str>,
    output: GraphOutput,
    since: Option<&str>,
    fields: edit::SummaryFields,
) -> Result<String> {
    let scope = query.map_or(Scope::Graph, |query| {
        if query == "*" {
            Scope::Graph
        } else {
            Scope::Find(
                query
                    .split(',')
                    .map(|part| part.trim().to_lowercase())
                    .collect::<Vec<_>>()
                    .join(","),
            )
        }
    });
    let query = match &scope {
        Scope::Graph => None,
        Scope::Find(query) => Some(query.as_str()),
    };
    if output == GraphOutput::CanonicalSummary {
        return canonical_graph(asset, graph, query, since, fields);
    }
    let cache = asset
        .use_cache
        .then(|| optional_cache(asset.path, graph, query, "known"))
        .flatten();
    let fingerprint = asset.fingerprint.clone();
    let previous = cached(&cache);
    let baseline = since.and_then(|revision| {
        let entry = previous.as_ref()?;
        if matches_revision(&entry.fingerprint, revision) {
            return Some((&entry.fingerprint, &entry.value));
        }
        entry.history.iter().find_map(|saved| {
            matches_revision(&saved.fingerprint, revision)
                .then_some((&saved.fingerprint, &saved.value))
        })
    });
    if let Some(entry) = &previous {
        if entry.fingerprint == fingerprint {
            if since.is_some() {
                return revision_response(
                    graph,
                    &fingerprint,
                    &entry.value,
                    baseline,
                    query,
                    output,
                );
            }
            let response = match output {
                GraphOutput::Changes => super::pin_delta::unchanged(graph),
                GraphOutput::Snapshot => entry.value.json.clone(),
                GraphOutput::Summary => {
                    super::pin_delta::summary(graph, &entry.value.json, &entry.value.nodes)?
                }
                GraphOutput::Numbered => {
                    numbered_snapshot(asset.graph(graph)?.1, &entry.value.json, &fingerprint)?
                }
                GraphOutput::CanonicalSummary => {
                    unreachable!("canonical views use their own history")
                }
            };
            return include_revision(&response, &fingerprint, query);
        }
    }

    let (package, model) = asset.graph(graph)?;
    let known = if since.is_some() {
        baseline.map(|(_, value)| value.nodes.as_slice())
    } else {
        previous.as_ref().map(|entry| entry.value.nodes.as_slice())
    };
    let view = model.view(package, graph, query, known)?;
    let value = Selection {
        json: serde_json::to_string(&view.snapshot)?,
        nodes: view.selection,
    };
    let response = if since.is_some() {
        revision_response(graph, &fingerprint, &value, baseline, query, output)?
    } else {
        let response = match (&previous, output) {
            (Some(entry), GraphOutput::Changes) => super::pin_delta::between(
                graph,
                &entry.value.json,
                &value.json,
                &view.removed_nodes,
            )?,
            (_, GraphOutput::Numbered) => numbered_snapshot(model, &value.json, &fingerprint)?,
            (_, GraphOutput::Summary) => {
                super::pin_delta::summary(graph, &value.json, &value.nodes)?
            }
            _ => value.json.clone(),
        };
        include_revision(&response, &fingerprint, query)?
    };
    remember_graph(&cache, previous, fingerprint, value);
    Ok(response)
}

fn remember_graph(
    cache: &Option<PinCache>,
    previous: Option<Entry>,
    fingerprint: String,
    value: Selection,
) {
    let mut history = Vec::new();
    if let Some(entry) = previous {
        history = entry.history;
        history.retain(|saved| saved.fingerprint != fingerprint);
        history.insert(
            0,
            Revision {
                fingerprint: entry.fingerprint,
                value: entry.value,
            },
        );
        history.truncate(HISTORY_LIMIT);
    }
    remember(
        cache,
        &Entry {
            schema: SCHEMA,
            fingerprint,
            value,
            history,
        },
    );
}

fn canonical_graph(
    asset: &mut AssetRead<'_>,
    graph: &str,
    query: Option<&str>,
    since: Option<&str>,
    fields: edit::SummaryFields,
) -> Result<String> {
    let scope = fields.projection().map(|name| format!("canonical-{name}"));
    let view = scope.as_deref().unwrap_or("canonical");
    let cache = asset
        .use_cache
        .then(|| optional_cache(asset.path, graph, query, view))
        .flatten();
    let fingerprint = asset.fingerprint.clone();
    let previous = cached(&cache);
    let matches_view = |value: &Selection, revision: &str| {
        matches_revision(&blake3::hash(value.json.as_bytes()).to_hex(), revision)
    };
    let baseline = since.and_then(|revision| {
        let entry = previous.as_ref()?;
        if matches_view(&entry.value, revision) {
            return Some(&entry.value);
        }
        entry
            .history
            .iter()
            .map(|saved| &saved.value)
            .find(|value| matches_view(value, revision))
    });
    let fresh = previous
        .as_ref()
        .and_then(|entry| matching_content(entry, &fingerprint, asset.historical));
    let updated = if fresh.is_none() {
        let view = if fields == edit::SummaryFields::Nodes {
            let package = asset.package()?;
            edit::GraphRead::open_nodes(package, graph)?.canonical_view(package, graph, query, baseline.is_some(), fields)?
        } else {
            let (package, model) = asset.graph(graph)?;
            model.canonical_view(package, graph, query, baseline.is_some(), fields)?
        };
        let snapshot = view.snapshot.as_ref().map(serde_json::to_string).transpose()?;
        let json = super::pin_delta::canonical_summary(
            graph,
            snapshot.as_deref(),
            &view.selection,
            &view.ids,
            view.titles,
            fields.projection(),
        )?;
        Some(Selection {
            json,
            nodes: Vec::new(),
        })
    } else {
        None
    };
    let current = fresh
        .or(updated.as_ref())
        .expect("one canonical view");
    let current_revision = blake3::hash(current.json.as_bytes()).to_hex();
    let mut response: Map<String, Value> = if let (Some(base), Some(revision)) = (baseline, since) {
        let delta =
            super::pin_delta::between_canonical_summaries(graph, &base.json, &current.json)?;
        let mut delta: Map<String, Value> = serde_json::from_str(&delta)?;
        delta.insert("base".into(), Value::String(revision[..16].into()));
        delta
    } else {
        serde_json::from_str(&current.json)?
    };
    response.insert("rev".into(), Value::String(current_revision[..16].into()));
    response.insert("editBase".into(), Value::String(fingerprint[..16].into()));
    if let Some(query) = query {
        response.insert("scope".into(), Value::String(query.into()));
    }
    if let Some(value) = updated {
        remember_graph(&cache, previous, fingerprint, value);
    }
    Ok(serde_json::to_string(&response)?)
}

pub fn saved_diff_snapshot(asset: &mut AssetRead<'_>, graph: &str) -> Result<super::pin_delta::SavedDiffSnapshot> {
    let view = if asset.historical { "git-diff-pins" } else { "diff-pins" };
    let cache = asset.use_cache.then(|| optional_cache(asset.path, graph, None, view)).flatten();
    let fingerprint = asset.fingerprint.clone();
    let previous = cached(&cache);
    if let Some(value) = previous.as_ref().and_then(|entry| matching_content(entry, &fingerprint, asset.historical)) {
        return Ok(serde_json::from_str(&value.json)?);
    }

    let (package, model) = asset.graph(graph)?;
    let view = model.diff_view(package, graph)?;
    let pins = serde_json::to_string(&view.snapshot.ok_or("Missing saved graph pins.")?)?;
    let snapshot = super::pin_delta::SavedDiffSnapshot {
        pins, nodes: view.selection, ids: view.ids, titles: view.titles,
    };
    if cache.is_some() {
        let value = Selection { nodes: Vec::new(), json: serde_json::to_string(&snapshot)? };
        remember_graph(&cache, previous, fingerprint, value);
    }
    Ok(snapshot)
}

fn matches_revision(fingerprint: &str, revision: &str) -> bool {
    matches!(revision.len(), 16 | 64)
        && fingerprint
            .get(..revision.len())
            .is_some_and(|prefix| prefix.eq_ignore_ascii_case(revision))
}

fn revision_response(
    graph: &str,
    fingerprint: &str,
    current: &Selection,
    baseline: Option<(&String, &Selection)>,
    query: Option<&str>,
    output: GraphOutput,
) -> Result<String> {
    let Some((base, previous)) = baseline else {
        if output == GraphOutput::Summary {
            return include_revision(
                &super::pin_delta::summary(graph, &current.json, &current.nodes)?,
                fingerprint,
                query,
            );
        }
        return include_revision(&current.json, fingerprint, query);
    };
    let response = if base == fingerprint
        || (output != GraphOutput::Summary && previous.json == current.json)
    {
        super::pin_delta::unchanged(graph)
    } else if output == GraphOutput::Summary {
        super::pin_delta::between_summaries(
            graph,
            (&previous.json, &previous.nodes),
            (&current.json, &current.nodes),
        )?
    } else {
        let removed = edit::removed_nodes(&previous.nodes, &current.nodes);
        super::pin_delta::between(graph, &previous.json, &current.json, &removed)?
    };
    let mut record: Map<String, Value> =
        serde_json::from_str(&include_revision(&response, fingerprint, query)?)?;
    record.insert("base".into(), Value::String(base[..16].into()));
    Ok(serde_json::to_string(&record)?)
}

fn include_revision(json: &str, fingerprint: &str, query: Option<&str>) -> Result<String> {
    let mut record: Map<String, Value> = serde_json::from_str(json)?;
    if !record.contains_key("base") {
        record.insert("rev".into(), Value::String(fingerprint[..16].into()));
    }
    if let Some(query) = query {
        record.insert("scope".into(), Value::String(query.into()));
    }
    Ok(serde_json::to_string(&record)?)
}
