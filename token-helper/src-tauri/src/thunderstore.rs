//! Mods from Thunderstore (thunderstore.io/c/northstar), the site Northstar's
//! mod managers install from.
//!
//! A Northstar package is a zip with a manifest.json and its mods under
//! `mods/<folder>/`, each folder with a mod.json. Installing one puts those
//! folders in R2Northstar/mods, with the packages it depends on (Northstar
//! itself excepted), converts their PC RPaks for the PS4 (rpak.rs) and their
//! water materials (water.rs), and
//! records what it installed in R2Northstar/thunderstore-mods.json, so an
//! update or removal touches only those folders.
//!
//! Thunderstore publishes no checksum for a package, so a download is
//! checked against the size it lists. Entries that would land outside the
//! mod's folder are skipped, as with PS4 Northstar's own release zips.

use crate::install::{agent, download, extract, megabytes, write_atomically};
use crate::rpak::{self, Ps4Shaders};
use crate::water;
use serde::Serialize;
use serde_json::{json, Map, Value};
use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

pub const PACKAGES_API: &str = "https://thunderstore.io/c/northstar/api/v1/package/";
const RECORD: &str = "thunderstore-mods.json";

/// One package, at its newest version.
#[derive(Clone, Debug, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Package {
    pub full_name: String, // Owner-Name
    pub owner: String,
    pub name: String,
    pub version: String,
    pub description: String,
    pub downloads: u64,
    pub categories: Vec<String>,
    pub url: String,
    #[serde(skip)]
    pub download_url: String,
    pub file_size: u64,
    #[serde(skip)]
    pub dependencies: Vec<String>, // Owner-Name, Northstar itself left out
    pub updated: String,
}

/// Northstar itself, which PS4 Northstar installs, and its release candidates.
fn is_northstar(full_name: &str) -> bool {
    full_name.to_ascii_lowercase().starts_with("northstar-")
}

/// Mod manager apps Thunderstore lists in every game; they aren't mods.
const NOT_MODS: [&str; 2] = ["ebkr-r2modman", "Kesomannen-GaleModManager"];

/// "Owner-Name-1.2.3" -> "Owner-Name".
fn without_version(dependency: &str) -> &str {
    dependency.rsplit_once('-').map_or(dependency, |(name, _)| name)
}

/// Thunderstore's package list, without deprecated, NSFW and Northstar's own packages.
pub fn parse_packages(text: &str) -> Result<Vec<Package>, String> {
    let list: Value = serde_json::from_str(text).map_err(|_| "Thunderstore's mod list couldn't be read.".to_string())?;
    let mut packages = Vec::new();
    for p in list.as_array().into_iter().flatten() {
        let full_name = p["full_name"].as_str().unwrap_or_default();
        if full_name.is_empty()
            || is_northstar(full_name)
            || NOT_MODS.contains(&full_name)
            || p["is_deprecated"] == true || p["has_nsfw_content"] == true {
            continue;
        }
        let versions = p["versions"].as_array().cloned().unwrap_or_default();
        let Some(newest) = versions.first() else { continue };
        let download_url = newest["download_url"].as_str().unwrap_or_default().to_string();
        if download_url.is_empty() {
            continue;
        }
        packages.push(Package {
            full_name: full_name.to_string(),
            owner: p["owner"].as_str().unwrap_or_default().to_string(),
            name: p["name"].as_str().unwrap_or_default().to_string(),
            version: newest["version_number"].as_str().unwrap_or_default().to_string(),
            description: newest["description"].as_str().unwrap_or_default().to_string(),
            downloads: versions.iter().filter_map(|v| v["downloads"].as_u64()).sum(),
            categories: p["categories"]
                .as_array()
                .into_iter()
                .flatten()
                .filter_map(|c| c.as_str().map(str::to_string))
                .collect(),
            url: p["package_url"].as_str().unwrap_or_default().to_string(),
            download_url,
            file_size: newest["file_size"].as_u64().unwrap_or(0),
            dependencies: newest["dependencies"]
                .as_array()
                .into_iter()
                .flatten()
                .filter_map(|d| d.as_str())
                .map(|d| without_version(d).to_string())
                .filter(|d| !is_northstar(d))
                .collect(),
            updated: p["date_updated"].as_str().unwrap_or_default().chars().take(10).collect(),
        });
    }
    Ok(packages)
}

pub fn fetch_packages(api: &str) -> Result<Vec<Package>, String> {
    let unreachable = || "Could not reach Thunderstore. Check the internet connection and try again.".to_string();
    let text = agent().get(api).call().map_err(|_| unreachable())?.into_string().map_err(|_| unreachable())?;
    parse_packages(&text)
}

/// Packages matching every word of `query` (in the name, owner, description
/// or categories), most downloaded first.
pub fn search<'a>(packages: &'a [Package], query: &str, limit: usize) -> Vec<&'a Package> {
    let words: Vec<String> = query.split_whitespace().map(|w| w.to_lowercase()).collect();
    let mut found: Vec<&Package> = packages
        .iter()
        .filter(|p| {
            let text = format!("{} {} {} {}", p.name.replace('_', " "), p.owner, p.description, p.categories.join(" "))
                .to_lowercase();
            words.iter().all(|w| text.contains(w.as_str()))
        })
        .collect();
    found.sort_by(|a, b| b.downloads.cmp(&a.downloads));
    found.truncate(limit);
    found
}

// ---- What's installed ----

/// An installed package, as recorded.
#[derive(Clone, Debug, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Installed {
    pub full_name: String,
    pub version: String,
    pub folders: Vec<String>,
    /// Installed only because another package needs it.
    pub dependency: bool,
}

fn record_path(mods: &Path) -> PathBuf {
    mods.parent().unwrap_or(mods).join(RECORD)
}

fn read_record(mods: &Path) -> Map<String, Value> {
    fs::read_to_string(record_path(mods))
        .ok()
        .and_then(|text| serde_json::from_str::<Value>(&text).ok())
        .and_then(|v| v["packages"].as_object().cloned())
        .unwrap_or_default()
}

fn write_record(mods: &Path, packages: &Map<String, Value>) -> Result<(), String> {
    let text = serde_json::to_string_pretty(&json!({ "packages": packages })).unwrap();
    write_atomically(&record_path(mods), text.as_bytes())
}

/// The packages installed in `mods` (an R2Northstar/mods folder), by name.
pub fn installed(mods: &Path) -> Vec<Installed> {
    read_record(mods)
        .into_iter()
        .map(|(full_name, v)| Installed {
            full_name,
            version: v["version"].as_str().unwrap_or_default().to_string(),
            folders: v["folders"]
                .as_array()
                .into_iter()
                .flatten()
                .filter_map(|f| f.as_str().map(str::to_string))
                .collect(),
            dependency: v["dependency"] == true,
        })
        .collect()
}

// ---- Installing ----

/// A safe folder name for a mod: one ordinary path component.
fn is_folder_name(name: &str) -> bool {
    !name.is_empty() && name != "." && name != ".." && !name.contains(['/', '\\', ':']) && !name.starts_with(' ')
}

/// What a package zip holds.
#[derive(Debug, Default)]
pub struct Contents {
    /// (zip prefix ending in "/", folder name) for each mod.
    pub mods: Vec<(String, String)>,
    pub has_plugins: bool,
}

pub fn contents(zip: &Path) -> Result<Contents, String> {
    let file = fs::File::open(zip).map_err(|e| e.to_string())?;
    let mut archive = zip::ZipArchive::new(file).map_err(|_| "The download isn't a valid zip.".to_string())?;
    let mut found = Contents::default();
    let mut seen = BTreeSet::new();
    for i in 0..archive.len() {
        let entry = archive.by_index(i).map_err(|e| e.to_string())?;
        let name = entry.name().replace('\\', "/");
        let parts: Vec<&str> = name.split('/').collect();
        if parts.iter().any(|p| p.eq_ignore_ascii_case("plugins")) || name.to_ascii_lowercase().ends_with(".dll") {
            found.has_plugins = true;
        }
        // <...>/mods/<folder>/mod.json
        if parts.len() >= 3 && parts[parts.len() - 1] == "mod.json" && parts[parts.len() - 3].eq_ignore_ascii_case("mods") {
            let folder = parts[parts.len() - 2];
            if is_folder_name(folder) && seen.insert(folder.to_string()) {
                let prefix = format!("{}/", parts[..parts.len() - 1].join("/"));
                found.mods.push((prefix, folder.to_string()));
            }
        }
    }
    Ok(found)
}

/// Installs `full_name` and what it depends on into `mods`. Returns a
/// sentence about what was done, including anything that won't work on a PS4.
pub fn install(
    packages: &[Package],
    full_name: &str,
    mods: &Path,
    ps4_shaders: &mut Ps4Shaders,
    progress: &dyn Fn(String),
) -> Result<String, String> {
    // The package, then its dependencies, each once.
    let mut order: Vec<&Package> = Vec::new();
    let mut queue = vec![full_name.to_string()];
    let mut missing = Vec::new();
    while let Some(name) = queue.pop() {
        if order.iter().any(|p| p.full_name.eq_ignore_ascii_case(&name)) {
            continue;
        }
        match packages.iter().find(|p| p.full_name.eq_ignore_ascii_case(&name)) {
            Some(p) => {
                order.push(p);
                queue.extend(p.dependencies.iter().cloned());
            }
            None if name.eq_ignore_ascii_case(full_name) => return Err(format!("{full_name} isn't on Thunderstore.")),
            None => missing.push(name),
        }
    }
    fs::create_dir_all(mods).map_err(|e| format!("Could not create {}: {e}", mods.display()))?;
    let work = std::env::temp_dir().join(format!("ps4-northstar-thunderstore-{}", std::process::id()));
    let _ = fs::remove_dir_all(&work);
    fs::create_dir_all(&work).map_err(|e| e.to_string())?;
    let result = install_all(&order, full_name, mods, &work, ps4_shaders, progress);
    let _ = fs::remove_dir_all(&work);
    let mut notes = result?;
    if !missing.is_empty() {
        notes.push(format!("It needs {}, which isn't on Thunderstore any more.", missing.join(", ")));
    }
    Ok(notes.join(" "))
}

fn install_all(
    order: &[&Package],
    requested: &str,
    mods: &Path,
    work: &Path,
    ps4_shaders: &mut Ps4Shaders,
    progress: &dyn Fn(String),
) -> Result<Vec<String>, String> {
    let mut record = read_record(mods);
    let mut notes = Vec::new();
    for package in order {
        let is_requested = package.full_name.eq_ignore_ascii_case(requested);
        let current = record.get(&package.full_name).and_then(|v| v["version"].as_str()).unwrap_or_default();
        if !is_requested && current == package.version {
            progress(format!("{} {} is already installed.", package.full_name, package.version));
            continue;
        }
        let zip = work.join(format!("{}.zip", package.full_name));
        progress(format!("Downloading {} {} ({})...", package.full_name, package.version, megabytes(package.file_size)));
        download(&package.download_url, &zip, None, &package.full_name, progress)?;
        let size = fs::metadata(&zip).map(|m| m.len()).unwrap_or(0);
        if package.file_size > 0 && size != package.file_size {
            return Err(format!("{} did not download correctly (its size doesn't match). Try again.", package.full_name));
        }
        let found = contents(&zip)?;
        if found.mods.is_empty() {
            if is_requested {
                return Err(format!(
                    "{} has no Northstar mod in it (no mods/<folder>/mod.json), so there's nothing to install.",
                    package.full_name
                ));
            }
            progress(format!("{} has no Northstar mod in it; skipped.", package.full_name));
            continue;
        }
        // An update replaces the folders the previous version installed.
        let previous: Vec<String> = record
            .get(&package.full_name)
            .and_then(|v| v["folders"].as_array().cloned())
            .unwrap_or_default()
            .iter()
            .filter_map(|f| f.as_str().map(str::to_string))
            .filter(|f| is_folder_name(f))
            .collect();
        for folder in previous.iter().chain(found.mods.iter().map(|(_, f)| f)) {
            let _ = fs::remove_dir_all(mods.join(folder));
        }
        let mut folders = Vec::new();
        for (prefix, folder) in &found.mods {
            let n = extract(&zip, prefix, &mods.join(folder))?;
            progress(format!("Installed {folder} ({n} files)."));
            let report = rpak::convert_mod(&mods.join(folder), ps4_shaders)?;
            if !report.shaders.is_empty() {
                progress(format!("Gave {}'s map shaders the PS4 game's own: {}.", folder, report.shaders.join(", ")));
            }
            if !report.converted.is_empty() {
                progress(format!("Converted {} for the PS4: {}.", folder, report.converted.join(", ")));
            }
            for (pak, reason) in &report.skipped {
                progress(format!("Couldn't convert {pak} in {folder} ({reason}); the game won't load it."));
                notes.push(if reason.starts_with("its PC shaders") {
                    format!(
                        "{folder}'s {pak} has PC shaders the PS4 can't run, and they couldn't be swapped for the PS4 game's, so the map won't load. Choose the PS4 game files and install it again."
                    )
                } else {
                    format!("{folder}'s {pak} couldn't be converted for the PS4, so its textures won't load.")
                });
            }
            let water = water::override_water(&mods.join(folder))?;
            if !water.is_empty() {
                progress(format!(
                    "Gave {folder}'s water a shader the PS4 has ({} material{}).",
                    water.len(),
                    if water.len() == 1 { "" } else { "s" }
                ));
            }
            folders.push(folder.clone());
        }
        if found.has_plugins {
            notes.push(format!("{} includes a plugin (a Windows DLL), which PS4 Northstar can't run.", package.full_name));
        }
        let was_dependency = record.get(&package.full_name).map_or(true, |v| v["dependency"] == true);
        record.insert(
            package.full_name.clone(),
            json!({
                "version": package.version,
                "folders": folders,
                "dependency": !is_requested && was_dependency,
                "installedAt": chrono::Local::now().to_rfc3339(),
            }),
        );
        write_record(mods, &record)?;
    }
    let requested = order.first().map(|p| format!("{} {}", p.full_name, p.version)).unwrap_or_default();
    let mut text = vec![format!("Installed {requested}.")];
    if order.len() > 1 {
        text[0] = format!(
            "Installed {requested}, with {}.",
            order[1..].iter().map(|p| p.full_name.as_str()).collect::<Vec<_>>().join(", ")
        );
    }
    text.extend(notes);
    Ok(text)
}

/// Removes a package's folders from `mods`. Packages it depended on stay.
pub fn remove(full_name: &str, mods: &Path, progress: &dyn Fn(String)) -> Result<String, String> {
    let mut record = read_record(mods);
    let Some(entry) = record.remove(full_name) else { return Err(format!("{full_name} isn't installed.")) };
    for folder in entry["folders"].as_array().into_iter().flatten().filter_map(|f| f.as_str()) {
        if is_folder_name(folder) && mods.join(folder).is_dir() {
            fs::remove_dir_all(mods.join(folder)).map_err(|e| format!("Could not remove {folder}: {e}"))?;
            progress(format!("Removed {folder}."));
        }
    }
    write_record(mods, &record)?;
    Ok(format!("Removed {full_name}."))
}

