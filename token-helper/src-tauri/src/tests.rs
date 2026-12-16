//! End-to-end tests with a fake EA app, Atlas and console, all on loopback.

use crate::gui::Ui;
use crate::lsx::{decrypt_hex, encrypt_hex, find_element, key};
use crate::options::Options;
use crate::service::{is_hex32, Service};
use serde_json::{json, Value};
use std::io::{BufRead, BufReader, Write};
use std::net::{TcpListener, TcpStream};
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

const FAKE_UID: &str = "1012345678901";
const FAKE_CODE: &str = "QUOxFAKEcodeForTests";
const CONSOLE_CODE: &str = "4821";

/// The EA app's SDK server: handshake, GetProfile, GetAuthCode, with an
/// unrelated event before every reply.
fn fake_lsx() -> u16 {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    thread::spawn(move || {
        for stream in listener.incoming().flatten() {
            thread::spawn(move || serve_fake_lsx(stream));
        }
    });
    port
}

fn serve_fake_lsx(stream: TcpStream) {
    let mut writer = stream.try_clone().unwrap();
    let mut reader = BufReader::new(stream);
    let mut send = |text: &str| {
        let _ = writer.write_all(format!("{text}\0").as_bytes());
    };
    let mut read = || {
        let mut message = Vec::new();
        match reader.read_until(0, &mut message) {
            Ok(n) if n > 0 => {
                message.pop();
                Some(String::from_utf8_lossy(&message).into_owned())
            }
            _ => None,
        }
    };
    let challenge = "00112233445566778899aabbccddeeff";
    send(&format!(r#"<LSX><Event sender="EALS"><Challenge key="{challenge}" version="3" build="fake"/></Event></LSX>"#));
    let Some(message) = read() else { return };
    let expected = encrypt_hex(&key(0), challenge);
    let accepted = find_element(&message, &["ChallengeResponse"]).is_some_and(|a| a["response"] == expected)
        && message.contains("<ContentId>1039093</ContentId>");
    if !accepted {
        send(r#"<LSX><Response id="0" sender="EALS"><ErrorSuccess Code="-1" Description="bad challenge"/></Response></LSX>"#);
        return;
    }
    let bytes = expected.as_bytes();
    let session = key((bytes[0] as u32) << 8 | bytes[1] as u32);
    send(&format!(r#"<LSX><Response id="0" sender="EALS"><ChallengeAccepted response="{expected}"/></Response></LSX>"#));
    while let Some(raw) = read() {
        let Some(plain) = decrypt_hex(&session, &raw) else { return };
        let id = find_element(&plain, &["Request"]).map(|a| a["id"].clone()).unwrap_or_default();
        let out = if find_element(&plain, &["GetProfile"]).is_some() {
            format!(r#"<GetProfileResponse UserIndex="0" UserId="{FAKE_UID}"/>"#)
        } else if let Some(code) = find_element(&plain, &["GetAuthCode"]) {
            if code["UserId"] == FAKE_UID && code["ClientId"] == "TITANFALL2-PC-SERVER" {
                format!(r#"<AuthCode value="{FAKE_CODE}"/>"#)
            } else {
                r#"<ErrorSuccess Code="-2" Description="bad client"/>"#.into()
            }
        } else {
            r#"<ErrorSuccess Code="-3" Description="unsupported"/>"#.into()
        };
        send(&encrypt_hex(&session, r#"<LSX><Event sender="EbisuSDK"><Login IsLoggedIn="true"/></Event></LSX>"#));
        send(&encrypt_hex(&session, &format!(r#"<LSX><Response id="{id}" sender="EbisuSDK">{out}</Response></LSX>"#)));
    }
}

fn respond(request: tiny_http::Request, status: u16, body: Value) {
    let header = tiny_http::Header::from_bytes("Content-Type", "application/json").unwrap();
    let _ = request.respond(tiny_http::Response::from_string(body.to_string()).with_status_code(status).with_header(header));
}

/// Atlas: mints a token for the fake EA code. Returns its URL and the tokens minted.
fn fake_atlas() -> (String, Arc<Mutex<Vec<String>>>) {
    let server = tiny_http::Server::http("127.0.0.1:0").unwrap();
    let url = format!("http://{}", server.server_addr().to_ip().unwrap());
    let tokens = Arc::new(Mutex::new(Vec::new()));
    let minted = Arc::clone(&tokens);
    thread::spawn(move || {
        for request in server.incoming_requests() {
            let agent = request.headers().iter().find(|h| h.field.equiv("User-Agent")).map(|h| h.value.to_string());
            let good = request.url() == format!("/client/origin_auth?id={FAKE_UID}&token={FAKE_CODE}")
                && agent.is_some_and(|a| a.starts_with("R2Northstar/"));
            if !good {
                respond(request, 403, json!({"success": false, "error": {"msg": "bad code"}}));
                continue;
            }
            let mut bytes = [0u8; 16];
            getrandom::getrandom(&mut bytes).unwrap();
            let token = hex::encode(bytes);
            minted.lock().unwrap().push(token.clone());
            respond(request, 200, json!({"success": true, "token": token}));
        }
    });
    (url, tokens)
}

/// The game's sign-in listener, as a console elsewhere: the code, or the key
/// of the helper it accepted last. Returns its port and the pushes it got.
fn fake_console() -> (u16, Arc<Mutex<Vec<Value>>>) {
    let server = tiny_http::Server::http("127.0.0.1:0").unwrap();
    let port = server.server_addr().to_ip().unwrap().port();
    let pushes = Arc::new(Mutex::new(Vec::<Value>::new()));
    let seen = Arc::clone(&pushes);
    thread::spawn(move || {
        let mut paired = String::new();
        for mut request in server.incoming_requests() {
            match request.url() {
                "/northstar/hello" => {
                    // Paired: the helper's key is the one this console accepted.
                    let offered = request
                        .headers()
                        .iter()
                        .find(|h| h.field.equiv("X-NorthstarPS4-Key"))
                        .map(|h| h.value.as_str().to_string())
                        .unwrap_or_default();
                    let is_paired = !paired.is_empty() && offered == paired;
                    respond(request, 200, json!({"app": "NorthstarPS4", "signedIn": false, "paired": is_paired}))
                }
                "/northstar/signin" => {
                    let mut body = String::new();
                    request.as_reader().read_to_string(&mut body).unwrap();
                    let push: Value = serde_json::from_str(&body).unwrap_or(Value::Null);
                    seen.lock().unwrap().push(push.clone());
                    let by_key = !paired.is_empty() && push["refreshKey"] == paired.as_str();
                    if push["code"] != CONSOLE_CODE && !by_key {
                        respond(request, 403, json!({"error": "wrong code; type the code shown on the PS4"}));
                    } else {
                        paired = push["refreshKey"].as_str().unwrap_or_default().to_string();
                        respond(request, 200, json!({"ok": true}));
                    }
                }
                _ => respond(request, 404, json!({"error": "not found"})),
            }
        }
    });
    (port, pushes)
}

fn free_port() -> u16 {
    TcpListener::bind("127.0.0.1:0").unwrap().local_addr().unwrap().port()
}

fn temp_dir(name: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("ns-helper-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    dir
}

fn test_options(name: &str, atlas: &str, lsx_port: u16, console_port: u16) -> Options {
    let dir = temp_dir(name);
    let key_file = dir.join("token-helper.json").display().to_string();
    let output = dir.join("atlas_identity.json").display().to_string();
    let args = [
        "--lsx-port", &lsx_port.to_string(), "--master-server", atlas,
        "--key-file", &key_file,
        "--output", &output,
        "--port", &free_port().to_string(), "--console-port", &console_port.to_string(),
        "--min-seconds-between-tokens", "0",
    ];
    Options::parse(args.iter().map(|s| s.to_string())).unwrap()
}

#[test]
fn mints_signs_in_and_serves() {
    let (atlas, tokens) = fake_atlas();
    let (console_port, pushes) = fake_console();
    let o = test_options("serve", &atlas, fake_lsx(), console_port);
    let state = crate::options::HelperState::load(&o.key_file).unwrap();
    let service = Service::new(o.settings(), state.key.clone());

    let identity = service.mint().unwrap();
    assert_eq!(identity.uid, FAKE_UID);
    assert_eq!(&identity.token, tokens.lock().unwrap().last().unwrap());

    assert!(service.hello("127.0.0.1"));
    assert_eq!(service.probe("127.0.0.1").paired, Some(false));
    let wrong = service.sign_in("127.0.0.1", "1111", &identity).unwrap_err();
    assert!(wrong.contains("wrong code"), "{wrong}");
    service.sign_in("127.0.0.1", "48-21", &identity).unwrap();
    let push = pushes.lock().unwrap().last().unwrap().clone();
    assert_eq!(push["playerToken"], identity.token.as_str());
    assert_eq!(push["uid"], FAKE_UID);
    assert_eq!(push["refreshKey"], state.key.as_str());
    assert_eq!(push["refreshUrl"], service.local_refresh_url().as_str());
    assert_eq!(service.probe("127.0.0.1").paired, Some(true));
    service.sign_in("127.0.0.1", "", &identity).unwrap(); // paired: no code

    service.start_serving(false).unwrap();
    service.set_write_identity_on_refresh(true);
    let get = |path: &str, key: &str| -> (u16, Value) {
        let mut request = ureq::get(&format!("http://127.0.0.1:{}{path}", o.port)).timeout(Duration::from_secs(10));
        if !key.is_empty() {
            request = request.set("X-NorthstarPS4-Key", key);
        }
        match request.call() {
            Ok(r) => (r.status(), serde_json::from_str(&r.into_string().unwrap()).unwrap_or(Value::Null)),
            Err(ureq::Error::Status(code, r)) => (code, serde_json::from_str(&r.into_string().unwrap()).unwrap_or(Value::Null)),
            Err(error) => panic!("{error}"),
        }
    };
    let (status, body) = get("/atlas/token", &state.key);
    assert_eq!(status, 200);
    assert_eq!(body["uid"], FAKE_UID);
    assert_eq!(&body["playerToken"], tokens.lock().unwrap().last().unwrap().as_str());
    let file = std::fs::read_to_string(&o.output).unwrap();
    assert!(file.contains(tokens.lock().unwrap().last().unwrap()) && file.contains(&service.local_refresh_url()));
    assert_eq!(get("/atlas/token", &"0".repeat(32)).0, 403);
    assert_eq!(get("/other", &state.key).0, 404);
    for event in service.events_since(0) {
        assert!(!event.text.contains(&identity.token) && !event.text.contains(&state.key), "secret in {}", event.text);
    }
    service.stop();
}

#[test]
fn reports_an_unreachable_ea_app() {
    let (atlas, _) = fake_atlas();
    let o = test_options("ea-down", &atlas, free_port(), free_port());
    let service = Service::new(o.settings(), "0".repeat(32));
    let error = service.mint().unwrap_err();
    assert!(error.contains("Could not reach the EA app"), "{error}");
}

#[test]
fn window_flow_signs_in_a_console() {
    let (atlas, tokens) = fake_atlas();
    let o = test_options("ui", &atlas, fake_lsx(), free_port());
    let ui = Ui::new(&o).unwrap();
    ui.start();
    let view = ui.reply(0, 0, 0);
    let view = serde_json::to_value(&view).unwrap();
    assert_eq!(view["ready"], true);
    assert_eq!(view["ea"]["kind"], "ok");
    assert!(view["result"]["text"].as_str().unwrap().contains("Choose where"), "{view}");

    let (console_port, pushes) = fake_console();
    let o2 = Options { console_port, ..o.clone() };
    // The same flow against the console, with the port it listens on.
    let ui = Ui::new(&o2).unwrap();
    ui.start();
    let result = |ui: &Arc<Ui>| serde_json::to_value(ui.reply(0, 0, 0)).unwrap()["result"].clone();
    // 127.0.0.1 answers hello here, so start() signs it in as this computer's game first; the
    // fake plays a remote console, which refuses that push without a code.
    ui.sign_in("remote", "127.0.0.1", "12");
    assert!(result(&ui)["text"].as_str().unwrap().contains("4-digit"));
    ui.sign_in("remote", "127.0.0.1", "1111");
    assert_eq!(result(&ui)["text"], "Wrong code; type the code shown on the PS4.");
    ui.sign_in("remote", "127.0.0.1", CONSOLE_CODE);
    let r = result(&ui);
    assert_eq!(r["kind"], "ok", "{r}");
    assert!(r["text"].as_str().unwrap().starts_with("Signed in Northstar on 127.0.0.1"));
    assert_eq!(&pushes.lock().unwrap().last().unwrap()["playerToken"], tokens.lock().unwrap().last().unwrap().as_str());
    let saved = std::fs::read_to_string(&o2.key_file).unwrap();
    assert!(saved.contains("\"console\": \"127.0.0.1\""), "{saved}");
    let events = ui.service.events_since(0);
    assert!(events.last().unwrap().text.ends_with("signed in Northstar on 127.0.0.1"));
    ui.service.stop();
}

#[test]
fn hex32_and_addresses() {
    assert!(is_hex32("0123456789abcdef0123456789abcdef"));
    assert!(!is_hex32("0123456789ABCDEF0123456789ABCDEF"));
    assert!(crate::service::is_address("192.168.1.20") && !crate::service::is_address("a/b") && !crate::service::is_address(""));
}

// ---- Installing ----

/// A zip of `files` (path, contents).
fn make_zip(path: &std::path::Path, files: &[(&str, &[u8])]) {
    let file = std::fs::File::create(path).unwrap();
    let mut zip = zip::ZipWriter::new(file);
    let options = zip::write::SimpleFileOptions::default().compression_method(zip::CompressionMethod::Deflated);
    for (name, data) in files {
        zip.start_file(*name, options).unwrap();
        zip.write_all(data).unwrap();
    }
    zip.finish().unwrap();
}

fn sha256_of(data: &[u8]) -> String {
    use sha2::{Digest, Sha256};
    hex::encode(Sha256::digest(data))
}

/// GitHub's releases API and downloads for `version`, served from `dir`.
/// `corrupt` serves the runtime with one byte changed.
fn fake_github(dir: PathBuf, version: &str, corrupt: bool) -> String {
    let server = tiny_http::Server::http("127.0.0.1:0").unwrap();
    let base = format!("http://{}", server.server_addr().to_ip().unwrap());
    let names = ["northstar_ps4.prx", "northstar-ps4-mods-test.zip", "northstar-custom-ps4-rpaks-test.zip", "northstar-mods-test.zip"];
    let assets: Vec<Value> = names
        .iter()
        .map(|name| {
            let data = std::fs::read(dir.join(name)).unwrap();
            json!({"name": name, "size": data.len(), "browser_download_url": format!("{base}/download/{name}"),
                   "digest": format!("sha256:{}", sha256_of(&data))})
        })
        .collect();
    let listing = json!([
        {"tag_name": "v9.9.9-draft", "draft": true, "prerelease": false, "assets": []},
        {"tag_name": version, "draft": false, "prerelease": true, "assets": assets},
    ]);
    thread::spawn(move || {
        for request in server.incoming_requests() {
            let url = request.url().to_string();
            if url.starts_with("/releases") {
                respond(request, 200, listing.clone());
            } else if let Some(name) = url.strip_prefix("/download/") {
                let mut data = std::fs::read(dir.join(name)).unwrap_or_default();
                if corrupt && name.ends_with(".prx") {
                    data[0] ^= 1;
                }
                let _ = request.respond(tiny_http::Response::from_data(data));
            } else {
                respond(request, 404, json!({}));
            }
        }
    });
    format!("{base}/releases")
}

#[test]
fn installs_updates_and_uninstalls() {
    use crate::install::{self, Eboot};
    let root = temp_dir("install");
    let release = root.join("release");
    let game = root.join("CUSA04013");
    std::fs::create_dir_all(&release).unwrap();
    std::fs::create_dir_all(game.join("vpk_ps4")).unwrap();
    std::fs::write(release.join("northstar_ps4.prx"), b"runtime v1").unwrap();
    make_zip(&release.join("northstar-ps4-mods-test.zip"), &[
        ("R2Northstar/mods/Northstar.PS4/mod.json", b"{}"),
        ("R2Northstar/mods/Northstar.DirectConnect/mod.json", b"{}"),
    ]);
    make_zip(&release.join("northstar-custom-ps4-rpaks-test.zip"), &[("R2Northstar/mods/Northstar.Custom/paks/a.rpak", b"ps4 pak")]);
    make_zip(&release.join("northstar-mods-test.zip"), &[
        ("R2Northstar/mods/Northstar.Client/mod.json", b"{}"),
        ("R2Northstar/mods/Northstar.Custom/mod.json", b"{}"),
        ("R2Northstar/mods/Northstar.Custom/paks/a.rpak", b"pc pak"),
        ("R2Northstar/mods/Northstar.CustomServers/mod.json", b"{}"),
        ("R2Northstar/mods/../../escape.txt", b"nope"),
        ("NorthstarLauncher.exe", b"not for the PS4"),
    ]);
    let original = install::tests::synthetic_eboot();
    std::fs::write(game.join("eboot.bin"), &original).unwrap();
    // Someone's own mod, and a stale file in Northstar.Client, before installing.
    std::fs::create_dir_all(game.join("R2Northstar/mods/Someone.Mod")).unwrap();
    std::fs::write(game.join("R2Northstar/mods/Someone.Mod/mod.json"), b"{}").unwrap();
    std::fs::create_dir_all(game.join("R2Northstar/mods/Northstar.Client")).unwrap();
    std::fs::write(game.join("R2Northstar/mods/Northstar.Client/stale.txt"), b"old").unwrap();

    let mut sources = install::Sources {
        releases_api: fake_github(release.clone(), "v1.0.0", false),
        northstar_zip_url: "http://127.0.0.1:1/unused".into(),
        northstar_zip_sha256: String::new(),
        vanilla_eboot_sha256: sha256_of(&original),
        patched_eboot_sha256: sha256_of(&install::patch_eboot(&original).unwrap()),
        thunderstore_api: String::new(),
    };
    assert_eq!(install::inspect(&game, &sources).eboot, Eboot::Original);
    let lines = Mutex::new(Vec::<String>::new());
    let progress = |line: String| lines.lock().unwrap().push(line);

    // Install.
    assert_eq!(install::install(&game, &sources, &progress).unwrap(), "v1.0.0");
    let info = install::inspect(&game, &sources);
    assert_eq!(info.eboot, Eboot::Bootstrapped);
    assert!(info.runtime_installed);
    assert_eq!(info.installed_version.as_deref(), Some("v1.0.0"));
    assert_eq!(std::fs::read(game.join("bin/ps4_retail/northstar_ps4.prx")).unwrap(), b"runtime v1");
    assert_eq!(std::fs::read(game.join("eboot.bin.northstar-stage2.bak")).unwrap(), original);
    let mods = game.join("R2Northstar/mods");
    for name in ["Northstar.Client", "Northstar.Custom", "Northstar.CustomServers", "Northstar.PS4", "Northstar.DirectConnect", "Someone.Mod"] {
        assert!(mods.join(name).join("mod.json").is_file(), "{name}");
    }
    assert!(!mods.join("Northstar.Client/stale.txt").exists(), "Northstar's own folders are replaced");
    assert_eq!(std::fs::read(mods.join("Northstar.Custom/paks/a.rpak")).unwrap(), b"ps4 pak", "converted paks win");
    assert!(!root.join("escape.txt").exists() && !game.join("escape.txt").exists());
    assert!(!game.join("NorthstarLauncher.exe").exists() && !mods.join("NorthstarLauncher.exe").exists());
    assert!(lines.lock().unwrap().iter().any(|l| l.contains("PS4 Northstar v1.0.0 is installed")));

    // Update: a new release; the bootstrap is already there.
    std::fs::write(release.join("northstar_ps4.prx"), b"runtime v2").unwrap();
    sources.releases_api = fake_github(release.clone(), "v1.0.1", false);
    assert_eq!(install::install(&game, &sources, &progress).unwrap(), "v1.0.1");
    assert_eq!(std::fs::read(game.join("bin/ps4_retail/northstar_ps4.prx")).unwrap(), b"runtime v2");
    assert!(lines.lock().unwrap().iter().any(|l| l.contains("already has the bootstrap")));

    // A download that doesn't match its checksum changes nothing.
    sources.releases_api = fake_github(release.clone(), "v1.0.2", true);
    let error = install::install(&game, &sources, &progress).unwrap_err();
    assert!(error.contains("did not download correctly"), "{error}");
    assert_eq!(install::inspect(&game, &sources).installed_version.as_deref(), Some("v1.0.1"));
    assert_eq!(std::fs::read(game.join("bin/ps4_retail/northstar_ps4.prx")).unwrap(), b"runtime v2");

    // Uninstall keeps the mods unless asked; the original eboot comes back.
    install::uninstall(&game, false, &sources, &progress).unwrap();
    assert_eq!(std::fs::read(game.join("eboot.bin")).unwrap(), original);
    assert!(!game.join("bin/ps4_retail/northstar_ps4.prx").exists());
    assert!(!game.join("eboot.bin.northstar-stage2.bak").exists());
    assert!(mods.join("Someone.Mod/mod.json").is_file());

    // Again, without a backup, and removing the mods: the bootstrap is taken out exactly.
    sources.releases_api = fake_github(release.clone(), "v1.0.3", false);
    install::install(&game, &sources, &progress).unwrap();
    std::fs::remove_file(game.join("eboot.bin.northstar-stage2.bak")).unwrap();
    install::uninstall(&game, true, &sources, &progress).unwrap();
    assert_eq!(std::fs::read(game.join("eboot.bin")).unwrap(), original);
    assert!(!game.join("R2Northstar").exists());

    // An eboot that isn't the original is refused, both ways, and left alone.
    let mut other = original.clone();
    other[10] = 1;
    std::fs::write(game.join("eboot.bin"), &other).unwrap();
    assert!(install::install(&game, &sources, &progress).is_err());
    assert!(install::uninstall(&game, false, &sources, &progress).is_err());
    assert_eq!(std::fs::read(game.join("eboot.bin")).unwrap(), other);
    let _ = std::fs::remove_dir_all(root);
}

// ---- Mods from Thunderstore ----

/// Thunderstore's package list and downloads, from `dir` (<Owner-Name>.zip each).
/// `packages` is (full name, version, dependencies); every download is listed
/// with its real size, except one named in `wrong_size`.
fn fake_thunderstore(dir: PathBuf, packages: &[(&str, &str, &[&str])], wrong_size: Option<&str>) -> String {
    let server = tiny_http::Server::http("127.0.0.1:0").unwrap();
    let base = format!("http://{}", server.server_addr().to_ip().unwrap());
    let mut list: Vec<Value> = packages
        .iter()
        .map(|(full_name, version, dependencies)| {
            let (owner, name) = full_name.split_once('-').unwrap();
            let size = std::fs::metadata(dir.join(format!("{full_name}.zip"))).map(|m| m.len()).unwrap_or(0);
            let size = if wrong_size == Some(*full_name) { size + 1 } else { size };
            json!({
                "full_name": full_name, "owner": owner, "name": name, "package_url": format!("{base}/p/{full_name}"),
                "is_deprecated": false, "has_nsfw_content": false, "categories": ["Mods"],
                "date_updated": "2026-12-01T00:00:00Z",
                "versions": [
                    {"version_number": version, "description": format!("{name} for tests"), "downloads": 10,
                     "download_url": format!("{base}/download/{full_name}"), "file_size": size,
                     "dependencies": dependencies},
                    {"version_number": "0.0.1", "downloads": 5, "download_url": "", "dependencies": []}
                ]
            })
        })
        .collect();
    list.push(json!({"full_name": "northstar-Northstar", "owner": "northstar", "name": "Northstar", "is_deprecated": false,
        "versions": [{"version_number": "1.31.15", "download_url": format!("{base}/download/none"), "dependencies": []}]}));
    list.push(json!({"full_name": "Old-Deprecated", "owner": "Old", "name": "Deprecated", "is_deprecated": true,
        "versions": [{"version_number": "1.0.0", "download_url": format!("{base}/download/none"), "dependencies": []}]}));
    let listing = Value::Array(list);
    thread::spawn(move || {
        for request in server.incoming_requests() {
            let url = request.url().to_string();
            if url == "/packages" {
                respond(request, 200, listing.clone());
            } else if let Some(name) = url.strip_prefix("/download/") {
                match std::fs::read(dir.join(format!("{name}.zip"))) {
                    Ok(data) => {
                        let _ = request.respond(tiny_http::Response::from_data(data));
                    }
                    Err(_) => respond(request, 404, json!({})),
                }
            } else {
                respond(request, 404, json!({}));
            }
        }
    });
    format!("{base}/packages")
}

#[test]
fn reads_and_searches_thunderstore() {
    use crate::thunderstore;
    let text = json!([
        {"full_name": "A-Skin_Pack", "owner": "A", "name": "Skin_Pack", "is_deprecated": false, "categories": ["Skins"],
         "versions": [{"version_number": "2.0.0", "description": "Gold", "downloads": 50, "download_url": "u", "file_size": 3,
                       "dependencies": ["northstar-Northstar-1.31.0", "B-Lib-1.0.0"]},
                      {"version_number": "1.0.0", "downloads": 25, "download_url": "u", "dependencies": []}]},
        {"full_name": "B-Lib", "owner": "B", "name": "Lib", "is_deprecated": false, "categories": [],
         "versions": [{"version_number": "1.0.0", "description": "Helpers", "downloads": 100, "download_url": "u", "dependencies": []}]},
        {"full_name": "C-Lewd", "owner": "C", "name": "Lewd", "has_nsfw_content": true,
         "versions": [{"version_number": "1.0.0", "download_url": "u", "dependencies": []}]},
        {"full_name": "northstar-NorthstarReleaseCandidate", "owner": "northstar", "name": "NorthstarReleaseCandidate",
         "versions": [{"version_number": "1.0.0", "download_url": "u", "dependencies": []}]}
    ])
    .to_string();
    let packages = thunderstore::parse_packages(&text).unwrap();
    assert_eq!(packages.iter().map(|p| p.full_name.as_str()).collect::<Vec<_>>(), ["A-Skin_Pack", "B-Lib"]);
    let skin = &packages[0];
    assert_eq!((skin.version.as_str(), skin.downloads, skin.file_size), ("2.0.0", 75, 3));
    assert_eq!(skin.dependencies, ["B-Lib"], "Northstar itself is left out");
    let names = |query: &str| -> Vec<String> {
        thunderstore::search(&packages, query, 10).iter().map(|p| p.full_name.clone()).collect()
    };
    assert_eq!(names(""), ["B-Lib", "A-Skin_Pack"], "most downloaded first");
    assert_eq!(names("skin pack"), ["A-Skin_Pack"], "words match the name with spaces");
    assert_eq!(names("GOLD skins"), ["A-Skin_Pack"], "description and categories, any case");
    assert!(names("nothing like this").is_empty());
    assert!(thunderstore::parse_packages("not json").is_err());
}

#[test]
fn installs_updates_and_removes_thunderstore_mods() {
    use crate::thunderstore;
    let mut no_ps4_shaders = || Err::<(PathBuf, String), String>("no PS4 game files".to_string());
    let root = temp_dir("thunderstore");
    let site = root.join("site");
    std::fs::create_dir_all(&site).unwrap();
    make_zip(&site.join("A-Skin.zip"), &[
        ("manifest.json", b"{}"),
        ("README.md", b"readme"),
        ("mods/A.Skin/mod.json", b"{\"Name\":\"A.Skin\"}"),
        ("mods/A.Skin/mod/scripts/a.nut", b"// a"),
        ("mods/A.Skin/../../../escape.txt", b"nope"),
        ("plugins/a.dll", b"MZ"),
    ]);
    make_zip(&site.join("B-Lib.zip"), &[("B-Lib/mods/B.Lib/mod.json", b"{}"), ("B-Lib/mods/B.Lib/b.nut", b"// b")]);
    make_zip(&site.join("C-NoMod.zip"), &[("manifest.json", b"{}"), ("icon.png", b"png")]);
    let packages: &[(&str, &str, &[&str])] = &[
        ("A-Skin", "1.0.0", &["northstar-Northstar-1.31.0", "B-Lib-1.0.0", "Gone-Missing-1.0.0"]),
        ("B-Lib", "1.0.0", &[]),
        ("C-NoMod", "1.0.0", &[]),
    ];
    let api = fake_thunderstore(site.clone(), packages, None);
    let catalog = thunderstore::fetch_packages(&api).unwrap();
    assert_eq!(catalog.len(), 3, "Northstar and deprecated packages are left out");

    let game = root.join("CUSA04013");
    let mods = game.join("R2Northstar/mods");
    std::fs::create_dir_all(mods.join("Someone.Mod")).unwrap();
    std::fs::write(mods.join("Someone.Mod/mod.json"), b"{}").unwrap();
    let lines = Mutex::new(Vec::<String>::new());
    let progress = |line: String| lines.lock().unwrap().push(line);

    // Install, with its dependency.
    let text = thunderstore::install(&catalog, "A-Skin", &mods, &mut no_ps4_shaders, &progress).unwrap();
    assert!(text.contains("Installed A-Skin 1.0.0, with B-Lib."), "{text}");
    assert!(text.contains("plugin"), "{text}");
    assert!(text.contains("Gone-Missing"), "{text}");
    assert_eq!(std::fs::read(mods.join("A.Skin/mod/scripts/a.nut")).unwrap(), b"// a");
    assert!(mods.join("B.Lib/b.nut").is_file(), "a mod nested below a folder in the zip");
    assert!(!mods.join("A.Skin/manifest.json").exists() && !mods.join("README.md").exists());
    assert!(!root.join("escape.txt").exists() && !game.join("escape.txt").exists() && !mods.join("escape.txt").exists());
    assert!(!mods.join("plugins").exists() && !mods.join("A.Skin/plugins").exists());
    assert!(mods.join("Someone.Mod/mod.json").is_file());
    let installed = thunderstore::installed(&mods);
    let a = installed.iter().find(|i| i.full_name == "A-Skin").unwrap();
    let b = installed.iter().find(|i| i.full_name == "B-Lib").unwrap();
    assert_eq!((a.version.as_str(), a.folders.as_slice(), a.dependency), ("1.0.0", &["A.Skin".to_string()][..], false));
    assert!(b.dependency);

    // An update replaces the folders the old version installed; a dependency
    // already at its newest version isn't downloaded again.
    make_zip(&site.join("A-Skin.zip"), &[("mods/A.Skin2/mod.json", b"{}")]);
    let packages: &[(&str, &str, &[&str])] =
        &[("A-Skin", "1.1.0", &["B-Lib-1.0.0"]), ("B-Lib", "1.0.0", &[]), ("C-NoMod", "1.0.0", &[])];
    let catalog = thunderstore::fetch_packages(&fake_thunderstore(site.clone(), packages, None)).unwrap();
    thunderstore::install(&catalog, "A-Skin", &mods, &mut no_ps4_shaders, &progress).unwrap();
    assert!(!mods.join("A.Skin").exists() && mods.join("A.Skin2/mod.json").is_file());
    assert!(lines.lock().unwrap().iter().any(|l| l.contains("B-Lib 1.0.0 is already installed")));
    // Installing the dependency itself makes it a mod of its own.
    thunderstore::install(&catalog, "B-Lib", &mods, &mut no_ps4_shaders, &progress).unwrap();
    assert!(!thunderstore::installed(&mods).iter().find(|i| i.full_name == "B-Lib").unwrap().dependency);

    // A package with no mod in it, one that isn't there, and a bad download change nothing.
    assert!(thunderstore::install(&catalog, "C-NoMod", &mods, &mut no_ps4_shaders, &progress).unwrap_err().contains("no Northstar mod"));
    assert!(thunderstore::install(&catalog, "Nobody-Here", &mods, &mut no_ps4_shaders, &progress).is_err());
    let catalog = thunderstore::fetch_packages(&fake_thunderstore(site.clone(), packages, Some("A-Skin"))).unwrap();
    let error = thunderstore::install(&catalog, "A-Skin", &mods, &mut no_ps4_shaders, &progress).unwrap_err();
    assert!(error.contains("did not download correctly"), "{error}");
    assert!(mods.join("A.Skin2/mod.json").is_file());

    // Removing takes out only that package's folders.
    thunderstore::remove("A-Skin", &mods, &progress).unwrap();
    assert!(!mods.join("A.Skin2").exists());
    assert!(mods.join("B.Lib/mod.json").is_file() && mods.join("Someone.Mod/mod.json").is_file());
    assert!(thunderstore::remove("A-Skin", &mods, &progress).is_err());
    assert_eq!(thunderstore::installed(&mods).len(), 1);
    let _ = std::fs::remove_dir_all(root);
}

/// A real mod's PC paks, when NS_TEST_RPAK_PC names a folder of them and
/// NS_TEST_RPAK_PS4 the same paks converted by scripts/Convert-NorthstarModRpaks.ps1:
/// the helper's conversion must give the same bytes.
#[test]
fn converts_rpaks_like_the_script() {
    let (Ok(pc), Ok(ps4)) = (std::env::var("NS_TEST_RPAK_PC"), std::env::var("NS_TEST_RPAK_PS4")) else { return };
    let mut no_ps4_shaders = || Err::<(PathBuf, String), String>("no PS4 game files".to_string());
    let root = temp_dir("rpak");
    let paks = root.join("Mod/paks");
    std::fs::create_dir_all(&paks).unwrap();
    for entry in std::fs::read_dir(&pc).unwrap().flatten() {
        std::fs::copy(entry.path(), paks.join(entry.file_name())).unwrap();
    }
    let report = crate::rpak::convert_mod(&root.join("Mod"), &mut no_ps4_shaders).unwrap();
    assert!(!report.converted.is_empty() && report.skipped.is_empty(), "{report:?}");
    for entry in std::fs::read_dir(&ps4).unwrap().flatten() {
        let name = entry.file_name();
        let lower = name.to_string_lossy().to_ascii_lowercase();
        if !(lower.ends_with(".rpak") || lower.ends_with(".starpak")) {
            continue;
        }
        assert!(std::fs::read(paks.join(&name)).unwrap() == std::fs::read(entry.path()).unwrap(), "{name:?} differs");
    }
    let _ = std::fs::remove_dir_all(root);
}

/// Against the real Thunderstore, when NS_TEST_THUNDERSTORE is set: a skin
/// with an RPak installs and is converted, and a script-only mod installs.
#[test]
fn live_thunderstore() {
    if std::env::var("NS_TEST_THUNDERSTORE").is_err() {
        return;
    }
    let mut no_ps4_shaders = || Err::<(PathBuf, String), String>("no PS4 game files".to_string());
    use crate::thunderstore;
    let catalog = thunderstore::fetch_packages(thunderstore::PACKAGES_API).unwrap();
    assert!(catalog.len() > 1000, "{}", catalog.len());
    let mods = temp_dir("live-thunderstore").join("R2Northstar/mods");
    let lines = Mutex::new(Vec::<String>::new());
    let progress = |line: String| lines.lock().unwrap().push(line);
    let text = thunderstore::install(&catalog, "smooshie-CAR_UwU", &mods, &mut no_ps4_shaders, &progress).unwrap();
    assert!(mods.join("TimeIsUnending.CAR UwU/paks/CAR UwU.rpak").is_file(), "{text}");
    assert!(lines.lock().unwrap().iter().any(|l| l.contains("Converted TimeIsUnending.CAR UwU")), "{:?}", lines.lock().unwrap());
    let text = thunderstore::install(&catalog, "S2Mods-SpeedometerV2", &mods, &mut no_ps4_shaders, &progress).unwrap();
    assert!(mods.join("S2.SpeedometerV2/mod.json").is_file(), "{text}");
    for line in lines.lock().unwrap().iter() {
        println!("{line}");
    }
    let _ = std::fs::remove_dir_all(mods.parent().unwrap().parent().unwrap());
}

/// The PS4 game files can be picked at the game folder, its paks folder or
/// the PS4 folder itself; the PC game's Win64 folder is refused.
#[test]
fn finds_the_ps4_paks_folder() {
    use crate::rpak::ps4_paks_dir;
    let root = temp_dir("ps4-paks");
    let game = root.join("CUSA04013");
    let paks = game.join("r2/paks/PS4");
    std::fs::create_dir_all(&paks).unwrap();
    std::fs::write(paks.join("common.rpak"), b"x").unwrap();
    for pick in [&game, &game.join("r2"), &game.join("r2/paks"), &paks] {
        assert_eq!(ps4_paks_dir(pick).as_deref(), Some(paks.as_path()), "{}", pick.display());
    }
    let pc = root.join("Titanfall2/r2/paks/Win64");
    std::fs::create_dir_all(&pc).unwrap();
    std::fs::write(pc.join("common.rpak"), b"x").unwrap();
    assert_eq!(ps4_paks_dir(&root.join("Titanfall2")), None);
    assert_eq!(ps4_paks_dir(&pc), None);
    assert_eq!(ps4_paks_dir(&root.join("missing")), None);
}

/// The shader index is kept in its cache while the paks are unchanged, and
/// a folder without shader sets is refused.
#[test]
fn caches_the_ps4_shader_index() {
    use crate::rpak::shader_index;
    let root = temp_dir("ps4-index");
    let paks = root.join("PS4");
    std::fs::create_dir_all(&paks).unwrap();
    std::fs::write(paks.join("common.rpak"), b"not an rpak").unwrap();
    let cache = root.join("index.txt");
    let quiet = |_: String| {};
    assert!(shader_index(&paks, &cache, &quiet).unwrap_err().contains("no shader"));
    let key = format!("# ps4-shader-index 1 1 11 {}\n", paks.display());
    std::fs::write(&cache, format!("{key}S 1 2 3 00 common.rpak x\n")).unwrap();
    assert_eq!(shader_index(&paks, &cache, &quiet).unwrap(), "S 1 2 3 00 common.rpak x\n");
    // A changed pak makes the cache stale, so the paks are read again.
    std::fs::write(paks.join("common.rpak"), b"still not an rpak").unwrap();
    assert!(shader_index(&paks, &cache, &quiet).is_err());
}

/// A real map mod with PC shaders (`NS_TEST_PS4_MAP`, its folder, not
/// changed) converted with the PS4 game files (`NS_TEST_PS4_GAME`): the
/// shaders are swapped and the water overridden.
#[test]
fn swaps_a_real_maps_shaders() {
    let (Ok(map), Ok(game)) = (std::env::var("NS_TEST_PS4_MAP"), std::env::var("NS_TEST_PS4_GAME")) else { return };
    fn copy(from: &std::path::Path, to: &std::path::Path) {
        std::fs::create_dir_all(to).unwrap();
        for entry in std::fs::read_dir(from).unwrap().flatten() {
            let target = to.join(entry.file_name());
            if entry.file_type().unwrap().is_dir() {
                copy(&entry.path(), &target);
            } else {
                std::fs::copy(entry.path(), target).unwrap();
            }
        }
    }
    // NS_TEST_PS4_MAP_OUT keeps the converted mod there, to try in the game.
    let keep = std::env::var("NS_TEST_PS4_MAP_OUT").ok().map(PathBuf::from);
    let root = temp_dir("real-map");
    let mod_folder = keep.unwrap_or_else(|| root.join("Map"));
    assert!(!std::path::Path::new(&map).starts_with(&mod_folder), "NS_TEST_PS4_MAP_OUT holds the map");
    let _ = std::fs::remove_dir_all(&mod_folder);
    copy(std::path::Path::new(&map), &mod_folder);
    let paks = crate::rpak::ps4_paks_dir(std::path::Path::new(&game)).expect("PS4 game files");
    let cache = root.join("ps4-shader-index.txt");
    let mut asked = 0;
    let mut ps4_shaders = || {
        asked += 1;
        let index = crate::rpak::shader_index(&paks, &cache, &|_| {})?;
        Ok((paks.clone(), index))
    };
    let report = crate::rpak::convert_mod(&mod_folder, &mut ps4_shaders).unwrap();
    assert!(!report.shaders.is_empty(), "{:?}", report.skipped);
    assert!(report.skipped.is_empty(), "{:?}", report.skipped);
    assert!(asked >= 1);
    let water = crate::water::override_water(&mod_folder).unwrap();
    assert!(!water.is_empty());
    for name in &report.shaders {
        let pak = std::fs::read(mod_folder.join("paks").join(name)).unwrap();
        assert_eq!(crate::rpak::pc_shaders(&pak), 0, "{name} still has PC shaders");
    }
    // The second time the index comes from its cache.
    let started = std::time::Instant::now();
    crate::rpak::shader_index(&paks, &cache, &|_| {}).unwrap();
    assert!(started.elapsed() < std::time::Duration::from_secs(5));
    let _ = std::fs::remove_dir_all(&root);
}
