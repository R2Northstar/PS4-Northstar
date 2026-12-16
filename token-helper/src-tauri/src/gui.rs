//! The helper's window. The page (ui/) polls `get_state` and calls `sign_in`
//! and `retry`; the work runs on background threads here, one step at a time,
//! so the window never stops responding. The page talks to this process over
//! Tauri's IPC only: nothing else on the computer or the network can drive it.

use crate::install::{self, FolderInfo, Sources};
use crate::options::{HelperState, Options, VERSION};
use crate::rpak;
use crate::service::{is_address, ConsoleStatus, Event, Identity, Service};
use crate::thunderstore::{self, Package};
use serde::Serialize;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex, OnceLock};
use std::thread;

#[derive(Clone, Default, Serialize)]
pub struct Message {
    pub text: String,
    pub kind: String, // "", "ok" or "error"
}

#[derive(Clone, Default, Serialize)]
pub struct View {
    pub ea: Message,
    pub retry: bool,
    pub ready: bool,
    pub busy: bool,
    pub mode: String, // "local" or "remote"
    pub address: String,
    pub form: u64, // bumped when the helper itself changes mode or address
    pub result: Message,
    // The EA account ID, which the page shows only on request so it is not
    // shared by accident in a screenshot.
    pub account: String,
    // The console this helper is paired with: its key, not a code, signs it in.
    pub paired: String,
}

/// The Install tab.
#[derive(Clone, Default, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct InstallView {
    pub folder: String,
    pub info: Option<FolderInfo>,
    pub status: Message,
    pub latest: String, // the newest release's version, once known
    pub action: String, // "", "Install", "Update to <version>" or "Reinstall"
    pub can_uninstall: bool,
    pub busy: bool,
    pub result: Message,
}

/// A Thunderstore package in the Mods tab's search results.
#[derive(Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ModRow {
    #[serde(flatten)]
    pub package: Package,
    pub installed: String, // the installed version, or ""
}

/// A package installed from Thunderstore.
#[derive(Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct InstalledRow {
    pub full_name: String,
    pub version: String,
    pub latest: String, // the newest version on Thunderstore, once known
    pub dependency: bool,
    pub folders: Vec<String>,
}

/// The Mods tab.
#[derive(Clone, Default, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ModsView {
    pub target: String, // "game" (the Install tab's folder) or "folder" (for a PS4)
    pub folder: String, // the folder for a PS4
    pub mods_dir: String, // where mods go, or "" when there's nowhere yet
    pub loaded: bool,   // Thunderstore's list is in
    pub total: usize,
    pub query: String,
    pub results: Vec<ModRow>,
    pub installed: Vec<InstalledRow>,
    pub busy: bool,
    pub working_on: String, // the package being installed or removed
    pub result: Message,
    /// The PS4 game files, for maps with PC shaders, or "" until they're needed.
    pub ps4_files: String,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
pub struct StateReply {
    #[serde(flatten)]
    view: View,
    events: Vec<Event>,
    install: InstallView,
    install_events: Vec<Event>,
    mods: ModsView,
    mods_events: Vec<Event>,
    version: &'static str,
}

pub struct Ui {
    pub service: Arc<Service>,
    state: Mutex<HelperState>,
    view: Mutex<View>,
    identity: Mutex<Option<Identity>>,
    output: String,
    sources: Sources,
    install: Mutex<InstallView>,
    install_log: Mutex<(u64, Vec<Event>)>,
    catalog: Mutex<Option<Arc<Vec<Package>>>>,
    mods: Mutex<ModsView>,
    mods_log: Mutex<(u64, Vec<Event>)>,
    /// For the folder picker during an install.
    app: OnceLock<tauri::AppHandle>,
    /// Where the PS4 shader index is kept (beside token-helper.json).
    data_dir: PathBuf,
    /// The PS4 game's paks folder and shader index, once read this session.
    ps4_shaders: Mutex<Option<(PathBuf, String)>>,
}

fn message(text: impl Into<String>, kind: &str) -> Message {
    Message { text: text.into(), kind: kind.into() }
}

fn sentence(text: &str) -> String {
    let mut chars = text.chars();
    let mut out: String = match chars.next() {
        Some(first) => first.to_uppercase().chain(chars).collect(),
        None => return String::new(),
    };
    if !out.ends_with('.') {
        out.push('.');
    }
    out
}

impl Ui {
    pub fn new(o: &Options) -> Result<Arc<Ui>, String> {
        let state = HelperState::load(&o.key_file)?;
        let service = Service::new(o.settings(), state.key.clone());
        let view = View {
            mode: if state.console.is_empty() { "local".into() } else { "remote".into() },
            address: state.console.clone(),
            ..View::default()
        };
        let install = InstallView { folder: state.game_folder.clone(), ..InstallView::default() };
        let mods = ModsView {
            target: if state.mods_folder.is_empty() { "game".into() } else { "folder".into() },
            folder: state.mods_folder.clone(),
            ps4_files: state.ps4_files.clone(),
            ..ModsView::default()
        };
        Ok(Arc::new(Ui {
            service,
            state: Mutex::new(state),
            view: Mutex::new(view),
            identity: Mutex::new(None),
            output: o.output.display().to_string(),
            sources: o.sources.clone(),
            install: Mutex::new(install),
            install_log: Mutex::new((0, Vec::new())),
            catalog: Mutex::new(None),
            mods: Mutex::new(mods),
            mods_log: Mutex::new((0, Vec::new())),
            app: OnceLock::new(),
            data_dir: o.key_file.parent().map(Path::to_path_buf).unwrap_or_default(),
            ps4_shaders: Mutex::new(None),
        }))
    }

    fn update(&self, change: impl FnOnce(&mut View)) {
        change(&mut self.view.lock().unwrap());
    }

    fn result(&self, text: impl Into<String>, kind: &str) {
        let text = text.into();
        self.update(|v| v.result = message(text, kind));
    }

    /// Marks the window busy; false if it already was.
    fn begin(&self) -> bool {
        let mut view = self.view.lock().unwrap();
        if view.busy {
            return false;
        }
        view.busy = true;
        true
    }

    fn end(&self) {
        self.update(|v| v.busy = false);
    }

    fn remembered(&self) -> String {
        self.state.lock().unwrap().console.clone()
    }

    pub fn reply(&self, since: u64, install_since: u64, mods_since: u64) -> StateReply {
        let install_events =
            self.install_log.lock().unwrap().1.iter().filter(|e| e.seq > install_since).cloned().collect();
        let mods_events = self.mods_log.lock().unwrap().1.iter().filter(|e| e.seq > mods_since).cloned().collect();
        let mut view = self.view.lock().unwrap().clone();
        view.paired = self.remembered();
        StateReply {
            view,
            events: self.service.events_since(since),
            install: self.install.lock().unwrap().clone(),
            install_events,
            mods: self.mods.lock().unwrap().clone(),
            mods_events,
            version: VERSION,
        }
    }

    // ---- The Install tab ----

    fn install_note(&self, text: &str) {
        note_to(&self.install_log, text);
    }

    fn mods_note(&self, text: &str) {
        note_to(&self.mods_log, text);
    }
}

fn note_to(log: &Mutex<(u64, Vec<Event>)>, text: &str) {
    {
        let mut log = log.lock().unwrap();
        log.0 += 1;
        let seq = log.0;
        log.1.push(Event { seq, text: format!("{}  {text}", chrono::Local::now().format("%H:%M:%S")) });
        let excess = log.1.len().saturating_sub(300);
        log.1.drain(..excess);
    }
}

impl Ui {

    fn begin_install(&self) -> bool {
        let mut view = self.install.lock().unwrap();
        if view.busy {
            return false;
        }
        view.busy = true;
        true
    }

    fn update_install(&self, change: impl FnOnce(&mut InstallView)) {
        change(&mut self.install.lock().unwrap());
    }

    /// Looks at the chosen folder and, when `check_release`, at the newest release.
    pub fn refresh_install(self: &Arc<Self>, check_release: bool) {
        let folder = self.install.lock().unwrap().folder.clone();
        if folder.is_empty() {
            self.update_install(|v| {
                v.info = None;
                v.status = message("Choose the Titanfall 2 game folder: the one with eboot.bin and vpk_ps4.", "");
                v.action.clear();
                v.can_uninstall = false;
            });
            if !check_release {
                return;
            }
        }
        let latest = if check_release {
            match install::latest_release(&self.sources) {
                Ok(release) => release.version,
                Err(error) => {
                    self.update_install(|v| v.result = message(error, "error"));
                    self.install.lock().unwrap().latest.clone()
                }
            }
        } else {
            self.install.lock().unwrap().latest.clone()
        };
        if folder.is_empty() {
            self.update_install(|v| v.latest = latest);
            return;
        }
        let info = install::inspect(&PathBuf::from(&folder), &self.sources);
        let installed = info.runtime_installed || info.eboot == install::Eboot::Bootstrapped;
        let action = if !info.installable() {
            String::new()
        } else if !installed {
            "Install".into()
        } else if !latest.is_empty() && info.installed_version.as_deref() != Some(latest.as_str()) {
            format!("Update to {latest}")
        } else {
            "Reinstall".into()
        };
        let kind = if !info.installable() {
            "error"
        } else if installed {
            "ok"
        } else {
            ""
        };
        self.update_install(|v| {
            v.status = message(info.describe(), kind);
            v.can_uninstall = installed && info.eboot != install::Eboot::Unknown;
            v.info = Some(info);
            v.latest = latest;
            v.action = action;
        });
    }

    pub fn set_game_folder(self: &Arc<Self>, folder: String) {
        {
            let mut state = self.state.lock().unwrap();
            state.game_folder = folder.clone();
            let _ = state.save();
        }
        self.update_install(|v| {
            v.folder = folder;
            v.result = Message::default();
        });
        self.refresh_install(false);
        self.refresh_mods();
    }

    // ---- The Mods tab ----

    /// The R2Northstar/mods folder mods go in: the game folder's, or the PS4 folder's.
    fn mods_dir(&self) -> Option<PathBuf> {
        let (target, folder) = {
            let mods = self.mods.lock().unwrap();
            (mods.target.clone(), mods.folder.clone())
        };
        let root = if target == "folder" { folder } else { self.install.lock().unwrap().folder.clone() };
        (!root.is_empty()).then(|| PathBuf::from(root).join("R2Northstar").join("mods"))
    }

    /// Recomputes what's installed where mods go, against Thunderstore's list.
    pub fn refresh_mods(&self) {
        let dir = self.mods_dir();
        let installed = dir.as_deref().map(thunderstore::installed).unwrap_or_default();
        let catalog = self.catalog.lock().unwrap().clone();
        let latest = |name: &str| -> String {
            catalog
                .as_ref()
                .and_then(|c| c.iter().find(|p| p.full_name == name).map(|p| p.version.clone()))
                .unwrap_or_default()
        };
        let rows: Vec<InstalledRow> = installed
            .iter()
            .map(|i| InstalledRow {
                full_name: i.full_name.clone(),
                version: i.version.clone(),
                latest: latest(&i.full_name),
                dependency: i.dependency,
                folders: i.folders.clone(),
            })
            .collect();
        let mut mods = self.mods.lock().unwrap();
        mods.mods_dir = dir.map(|d| d.display().to_string()).unwrap_or_default();
        for row in mods.results.iter_mut() {
            row.installed = installed
                .iter()
                .find(|i| i.full_name == row.package.full_name)
                .map(|i| i.version.clone())
                .unwrap_or_default();
        }
        mods.installed = rows;
    }

    /// Thunderstore's list, fetched the first time it's needed.
    fn catalog(&self) -> Result<Arc<Vec<Package>>, String> {
        if let Some(catalog) = self.catalog.lock().unwrap().clone() {
            return Ok(catalog);
        }
        self.update_mods(|v| v.result = message("Getting the mod list from Thunderstore...", ""));
        let packages = Arc::new(thunderstore::fetch_packages(&self.sources.thunderstore_api)?);
        *self.catalog.lock().unwrap() = Some(Arc::clone(&packages));
        self.update_mods(|v| {
            v.loaded = true;
            v.total = packages.len();
            v.result = Message::default();
        });
        Ok(packages)
    }

    fn update_mods(&self, change: impl FnOnce(&mut ModsView)) {
        change(&mut self.mods.lock().unwrap());
    }

    pub fn search_mods(&self, query: String) {
        self.update_mods(|v| v.query = query.clone());
        let catalog = match self.catalog() {
            Ok(catalog) => catalog,
            Err(error) => return self.update_mods(|v| v.result = message(error, "error")),
        };
        // A newer search may have started while the list was loading.
        if self.mods.lock().unwrap().query != query {
            return;
        }
        let results: Vec<ModRow> = thunderstore::search(&catalog, &query, 40)
            .into_iter()
            .map(|p| ModRow { package: p.clone(), installed: String::new() })
            .collect();
        self.update_mods(|v| v.results = results);
        self.refresh_mods();
    }

    fn begin_mods(&self, name: &str) -> bool {
        let mut view = self.mods.lock().unwrap();
        if view.busy {
            return false;
        }
        view.busy = true;
        view.working_on = name.to_string();
        true
    }

    fn end_mods(&self, outcome: Result<String, String>) {
        if let Err(error) = &outcome {
            self.mods_note(error);
        }
        self.update_mods(|v| {
            v.busy = false;
            v.working_on.clear();
            v.result = match outcome {
                Ok(text) => message(text, "ok"),
                Err(error) => message(error, "error"),
            };
        });
        self.refresh_mods();
    }

    fn no_mods_dir(&self) -> String {
        if self.mods.lock().unwrap().target == "folder" {
            "Choose the folder to put mods in for your PS4.".into()
        } else {
            "Choose the game folder on the Install tab first.".into()
        }
    }

    pub fn install_mod(self: &Arc<Self>, full_name: String) {
        if !self.begin_mods(&full_name) {
            return;
        }
        let outcome = (|| {
            let dir = self.mods_dir().ok_or_else(|| self.no_mods_dir())?;
            let catalog = self.catalog()?;
            self.update_mods(|v| v.result = message(format!("Installing {full_name}..."), ""));
            let ui = Arc::clone(self);
            let shaders_ui = Arc::clone(self);
            let mut ps4_shaders = move || shaders_ui.ps4_shaders();
            let text =
                thunderstore::install(&catalog, &full_name, &dir, &mut ps4_shaders, &move |line| ui.mods_note(&line))?;
            Ok(format!("{text} Restart the game to load it."))
        })();
        self.end_mods(outcome);
    }

    pub fn remove_mod(self: &Arc<Self>, full_name: String) {
        if !self.begin_mods(&full_name) {
            return;
        }
        let outcome = (|| {
            let dir = self.mods_dir().ok_or_else(|| self.no_mods_dir())?;
            let ui = Arc::clone(self);
            thunderstore::remove(&full_name, &dir, &move |line| ui.mods_note(&line))
        })();
        self.end_mods(outcome);
    }

    /// Remembers the PS4 game files, if `folder` holds them.
    fn set_ps4_files(&self, folder: &Path) -> Result<PathBuf, String> {
        let paks = rpak::ps4_paks_dir(folder).ok_or_else(|| {
            format!(
                "{} doesn't have the PS4 game's paks. Choose the PS4 Titanfall 2 game folder: the one with r2\\paks\\PS4 in it.",
                folder.display()
            )
        })?;
        let text = folder.display().to_string();
        {
            let mut state = self.state.lock().unwrap();
            if state.ps4_files != text {
                state.ps4_files = text.clone();
                let _ = state.save();
            }
        }
        let mut cached = self.ps4_shaders.lock().unwrap();
        if cached.as_ref().is_some_and(|(dir, _)| *dir != paks) {
            *cached = None;
        }
        drop(cached);
        self.update_mods(|v| v.ps4_files = text);
        Ok(paks)
    }

    fn pick_ps4_files(&self) -> Option<PathBuf> {
        use tauri_plugin_dialog::DialogExt;
        let app = self.app.get()?;
        app.dialog()
            .file()
            .set_title("Choose your PS4 Titanfall 2 game files (the folder with r2\\paks\\PS4 in it)")
            .blocking_pick_folder()
            .and_then(|p| p.into_path().ok())
    }

    /// The PS4 game's paks and shader index, for a mod with PC shaders: from
    /// the folder chosen before, else the Install tab's game folder (shadPS4's
    /// copy of the game has them), else the player is asked. The folder is
    /// remembered once it is found.
    fn ps4_shaders(&self) -> Result<(PathBuf, String), String> {
        if let Some(cached) = self.ps4_shaders.lock().unwrap().clone() {
            return Ok(cached);
        }
        let saved = self.state.lock().unwrap().ps4_files.clone();
        let game = self.install.lock().unwrap().folder.clone();
        let found = [saved, game].into_iter().filter(|f| !f.is_empty()).map(PathBuf::from).find(|f| rpak::ps4_paks_dir(f).is_some());
        let folder = match found {
            Some(folder) => folder,
            None => {
                self.mods_note("This mod has map shaders made for PC. Choose your PS4 game files, so they can be swapped for the PS4 game's own.");
                self.update_mods(|v| v.result = message("Choose your PS4 Titanfall 2 game files (the folder with r2\\paks\\PS4 in it)...", ""));
                self.pick_ps4_files().ok_or_else(|| "no PS4 game files were chosen".to_string())?
            }
        };
        let paks = self.set_ps4_files(&folder)?;
        let cache = self.data_dir.join("ps4-shader-index.txt");
        let index = rpak::shader_index(&paks, &cache, &|line| self.mods_note(&line))?;
        *self.ps4_shaders.lock().unwrap() = Some((paks.clone(), index.clone()));
        Ok((paks, index))
    }

    /// Mods go in the game folder ("game"), or in the PS4 folder ("folder"):
    /// `folder` when given, else the one chosen before.
    pub fn set_mods_target(&self, target: &str, folder: Option<String>) {
        let folder = folder.unwrap_or_else(|| self.mods.lock().unwrap().folder.clone());
        let to_folder = target == "folder" && !folder.is_empty();
        {
            let mut state = self.state.lock().unwrap();
            state.mods_folder = if to_folder { folder.clone() } else { String::new() };
            let _ = state.save();
        }
        self.update_mods(|v| {
            v.target = if to_folder { "folder".into() } else { "game".into() };
            if !folder.is_empty() {
                v.folder = folder;
            }
            v.result = Message::default();
        });
        self.refresh_mods();
    }

    pub fn run_install(self: &Arc<Self>) {
        if !self.begin_install() {
            return;
        }
        let folder = PathBuf::from(self.install.lock().unwrap().folder.clone());
        self.update_install(|v| v.result = message("Installing...", ""));
        let ui = Arc::clone(self);
        let outcome = install::install(&folder, &self.sources, &move |line| ui.install_note(&line));
        if let Err(error) = &outcome {
            self.install_note(error);
        }
        self.update_install(|v| {
            v.busy = false;
            v.result = match &outcome {
                Ok(version) => message(
                    format!("PS4 Northstar {version} is installed. Start Titanfall 2 in shadPS4, then sign in on the Sign in tab."),
                    "ok",
                ),
                Err(error) => message(error.clone(), "error"),
            };
        });
        self.refresh_install(false);
    }

    pub fn run_uninstall(self: &Arc<Self>, remove_mods: bool) {
        if !self.begin_install() {
            return;
        }
        let folder = PathBuf::from(self.install.lock().unwrap().folder.clone());
        let ui = Arc::clone(self);
        let outcome = install::uninstall(&folder, remove_mods, &self.sources, &move |line| ui.install_note(&line));
        if let Err(error) = &outcome {
            self.install_note(error);
        }
        self.update_install(|v| {
            v.busy = false;
            v.result = match &outcome {
                Ok(()) => message("PS4 Northstar is uninstalled. The game starts as normal again.", "ok"),
                Err(error) => message(error.clone(), "error"),
            };
        });
        self.refresh_install(false);
    }

    /// Gets a token, then signs in a game running on this computer or the
    /// console paired last time.
    pub fn start(self: &Arc<Self>) {
        if !self.begin() {
            return;
        }
        self.update(|v| {
            v.ea = message("Getting a token from the EA app...", "");
            v.retry = false;
        });
        let identity = match self.service.mint() {
            Ok(identity) => identity,
            Err(error) => {
                self.update(|v| {
                    v.ea = message(error, "error");
                    v.retry = true;
                    v.ready = false;
                    v.result = Message::default();
                    v.busy = false;
                });
                return;
            }
        };
        let account = identity.uid.clone();
        *self.identity.lock().unwrap() = Some(identity);
        self.update(|v| {
            v.ea = message("Signed in to EA.", "ok");
            v.account = account;
            v.ready = true;
            v.result = message("Looking for Northstar...", "");
        });
        let console = self.remembered();
        let here = self.service.hello("127.0.0.1");
        let status = if here || console.is_empty() { ConsoleStatus::default() } else { self.service.probe(&console) };
        // A game too old to say whether it is paired is tried with the key.
        let paired = status.found && status.paired != Some(false);
        self.end();
        if here {
            self.update(|v| {
                v.mode = "local".into();
                v.form += 1;
            });
            self.sign_in("local", "", "");
        } else if paired {
            self.update(|v| {
                v.mode = "remote".into();
                v.address = console.clone();
                v.form += 1;
            });
            self.sign_in("remote", &console, "");
        } else if status.found {
            self.update(|v| {
                v.mode = "remote".into();
                v.address = console.clone();
                v.form += 1;
            });
            self.result(format!("Northstar on {console} needs pairing again: type the code it shows."), "");
        } else if !console.is_empty() {
            self.result(format!("Northstar is not running on {console}. Start it, then select Sign in."), "");
        } else {
            self.result("Choose where Northstar is running, then select Sign in.", "");
        }
    }

    pub fn sign_in(self: &Arc<Self>, mode: &str, address: &str, code: &str) {
        let remote = mode == "remote";
        let target = if remote { address.trim().to_string() } else { "127.0.0.1".to_string() };
        let code = code.trim();
        if remote {
            if !is_address(&target) {
                return self.result("Type the address the game shows, for example 192.168.1.20.", "error");
            }
            let four_digits = code.len() == 4 && code.bytes().all(|b| b.is_ascii_digit());
            // No code for a console that says it holds this helper's key, or,
            // when it is too old to say, for the one paired last time.
            let paired = match self.service.probe(&target).paired {
                Some(paired) => paired,
                None => target == self.remembered(),
            };
            if !four_digits && !(code.is_empty() && paired) {
                return self.result("Type the 4-digit code the game shows.", "error");
            }
        }
        if !self.begin() {
            return;
        }
        self.result("Signing in...", "");
        let outcome = self.sign_in_steps(remote, &target, code);
        match outcome {
            Ok(text) => self.result(text, "ok"),
            Err(text) => self.result(text, "error"),
        }
        self.end();
    }

    fn sign_in_steps(self: &Arc<Self>, remote: bool, target: &str, code: &str) -> Result<String, String> {
        // A token from the last minute is reused; an older one is replaced.
        let identity = self.service.mint()?;
        *self.identity.lock().unwrap() = Some(identity.clone());
        let mut saved = false;
        if !remote {
            if self.service.hello(target) {
                self.service.sign_in(target, "", &identity).map_err(|e| sentence(&e))?;
            } else {
                self.service
                    .write_identity(&identity, &self.service.local_refresh_url())
                    .map_err(|e| format!("Could not save the sign-in to {}: {e}", self.output))?;
                saved = true;
            }
        } else {
            self.service.sign_in(target, code, &identity).map_err(|e| sentence(&e))?;
        }

        self.service.set_write_identity_on_refresh(!remote);
        let serving = self.service.start_serving(remote);
        let text = if remote {
            {
                let mut state = self.state.lock().unwrap();
                state.console = target.to_string();
                let _ = state.save();
            }
            self.service.note(&format!("signed in Northstar on {target}"));
            format!("Signed in Northstar on {target}. Select Launch Northstar in the game.")
        } else if saved {
            self.service.note("saved the sign-in for shadPS4 on this computer");
            "Saved. Northstar in shadPS4 on this computer picks up the sign-in when it starts.".to_string()
        } else {
            self.service.note("signed in Northstar in shadPS4 on this computer");
            "Signed in Northstar in shadPS4 on this computer. Select Launch Northstar in the game.".to_string()
        };
        match serving {
            Ok(()) => Ok(text),
            Err(error) => Err(format!("{text} But {error}")),
        }
    }
}

#[tauri::command]
fn get_state(ui: tauri::State<Arc<Ui>>, since: u64, install_since: u64, mods_since: u64) -> StateReply {
    ui.reply(since, install_since, mods_since)
}

#[tauri::command]
fn search_mods(ui: tauri::State<Arc<Ui>>, query: String) {
    let ui = Arc::clone(&ui);
    thread::spawn(move || ui.search_mods(query));
}

#[tauri::command]
fn install_mod(ui: tauri::State<Arc<Ui>>, full_name: String) {
    let ui = Arc::clone(&ui);
    thread::spawn(move || ui.install_mod(full_name));
}

#[tauri::command]
fn remove_mod(ui: tauri::State<Arc<Ui>>, full_name: String) {
    let ui = Arc::clone(&ui);
    thread::spawn(move || ui.remove_mod(full_name));
}

#[tauri::command]
fn set_mods_target(ui: tauri::State<Arc<Ui>>, target: String) {
    ui.set_mods_target(&target, None);
}

/// Picks the folder mods go in for a PS4; they go in R2Northstar/mods inside it.
#[tauri::command]
async fn choose_mods_folder(app: tauri::AppHandle, ui: tauri::State<'_, Arc<Ui>>) -> Result<(), String> {
    use tauri_plugin_dialog::DialogExt;
    let picked = app
        .dialog()
        .file()
        .set_title("Choose a folder for your PS4's mods (they go in R2Northstar\\mods inside it)")
        .blocking_pick_folder();
    if let Some(path) = picked.and_then(|p| p.into_path().ok()) {
        ui.set_mods_target("folder", Some(path.display().to_string()));
    }
    Ok(())
}

/// Picks the PS4 game files, for maps whose shaders are made for PC.
#[tauri::command]
async fn choose_ps4_files(ui: tauri::State<'_, Arc<Ui>>) -> Result<(), String> {
    let ui = Arc::clone(&ui);
    tauri::async_runtime::spawn_blocking(move || {
        if let Some(folder) = ui.pick_ps4_files() {
            let outcome = ui.set_ps4_files(&folder);
            ui.update_mods(|v| {
                v.result = match outcome {
                    Ok(_) => message("Saved. Maps with PC shaders get the PS4 game's own from there.", "ok"),
                    Err(error) => message(error, "error"),
                }
            });
        }
    })
    .await
    .map_err(|e| e.to_string())
}

/// Opens the system folder picker. Async, so the window's thread isn't blocked while it's open.
#[tauri::command]
async fn choose_game_folder(app: tauri::AppHandle, ui: tauri::State<'_, Arc<Ui>>) -> Result<(), String> {
    use tauri_plugin_dialog::DialogExt;
    let picked = app
        .dialog()
        .file()
        .set_title("Choose the Titanfall 2 game folder (the one with eboot.bin)")
        .blocking_pick_folder();
    if let Some(path) = picked.and_then(|p| p.into_path().ok()) {
        let ui = Arc::clone(&ui);
        thread::spawn(move || ui.set_game_folder(path.display().to_string()));
    }
    Ok(())
}

#[tauri::command]
fn check_install(ui: tauri::State<Arc<Ui>>) {
    let ui = Arc::clone(&ui);
    thread::spawn(move || ui.refresh_install(true));
}

#[tauri::command]
fn install_now(ui: tauri::State<Arc<Ui>>) {
    let ui = Arc::clone(&ui);
    thread::spawn(move || ui.run_install());
}

#[tauri::command]
fn uninstall_now(ui: tauri::State<Arc<Ui>>, remove_mods: bool) {
    let ui = Arc::clone(&ui);
    thread::spawn(move || ui.run_uninstall(remove_mods));
}

/// Whether Northstar is running at an address, and paired with this helper,
/// for the page to leave out the code box.
#[tauri::command]
async fn check_console(ui: tauri::State<'_, Arc<Ui>>, address: String) -> Result<ConsoleStatus, String> {
    let ui = Arc::clone(&ui);
    tauri::async_runtime::spawn_blocking(move || ui.service.probe(address.trim()))
        .await
        .map_err(|e| e.to_string())
}

#[tauri::command]
fn sign_in(ui: tauri::State<Arc<Ui>>, mode: String, address: String, code: String) -> bool {
    let ready = ui.view.lock().unwrap().ready;
    if ready {
        let ui = Arc::clone(&ui);
        thread::spawn(move || ui.sign_in(&mode, &address, &code));
    }
    ready
}

#[tauri::command]
fn retry(ui: tauri::State<Arc<Ui>>) {
    let ui = Arc::clone(&ui);
    thread::spawn(move || ui.start());
}

pub fn run(o: &Options) -> i32 {
    let ui = match Ui::new(o) {
        Ok(ui) => ui,
        Err(error) => {
            eprintln!("{error}");
            return 1;
        }
    };
    let starter = Arc::clone(&ui);
    thread::spawn(move || starter.start());
    let checker = Arc::clone(&ui);
    thread::spawn(move || {
        checker.refresh_install(true);
        checker.refresh_mods();
    });
    let for_setup = Arc::clone(&ui);
    let result = tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .setup(move |app| {
            let _ = for_setup.app.set(app.handle().clone());
            Ok(())
        })
        .manage(Arc::clone(&ui))
        .invoke_handler(tauri::generate_handler![
            get_state,
            check_console,
            sign_in,
            retry,
            choose_game_folder,
            check_install,
            install_now,
            uninstall_now,
            search_mods,
            install_mod,
            remove_mod,
            set_mods_target,
            choose_mods_folder,
            choose_ps4_files
        ])
        .run(tauri::generate_context!());
    ui.service.stop();
    match result {
        Ok(()) => 0,
        Err(error) => {
            eprintln!("The window could not open: {error}");
            1
        }
    }
}
