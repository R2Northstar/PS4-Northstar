//! Water for maps ported from Titanfall 1.
//!
//! Their water materials use the old `Water` shader, which the map ships for
//! PC (shaders/fxc/water_*40.vcs in its VPK). The PS4 game has no Water
//! shader, and a map with one crashes while it draws. Each such material is
//! overridden with a loose `mod/materials/...vmt` using `Refract`, which the
//! PS4 game has, with a normal map from mp_common (mounted on every
//! multiplayer map): murky, slightly rippled water. A loose file in a mod's
//! mod/ folder wins over its VPK, as on PC.

use std::fs;
use std::path::{Path, PathBuf};

pub const REFRACT_WATER: &str = "\"Refract\"
{
\t\"$normalmap\" \"world/windows/glass_waterfall_nml\"
\t\"$refracttint\" \"{ 70 92 84 }\"
\t\"$refractamount\" \"0.04\"
\t\"$surfaceprop\" \"water\"
\t\"Proxies\"
\t{
\t\t\"TextureScroll\"
\t\t{
\t\t\t\"texturescrollvar\" \"$bumptransform\"
\t\t\t\"texturescrollrate\" \".02\"
\t\t\t\"texturescrollangle\" \"25\"
\t\t}
\t}
}
";

/// Whether a VMT's shader (its first word, quoted or not) is `Water`.
pub fn is_water_vmt(text: &str) -> bool {
    let mut rest = text.trim_start_matches('\u{feff}');
    loop {
        rest = rest.trim_start();
        if let Some(after) = rest.strip_prefix("//") {
            rest = after.split_once('\n').map_or("", |(_, r)| r);
        } else {
            break;
        }
    }
    let word: String = rest
        .trim_start_matches('"')
        .chars()
        .take_while(|c| c.is_ascii_alphanumeric() || *c == '_')
        .collect();
    word.eq_ignore_ascii_case("water")
}

fn u16_at(b: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_le_bytes(b.get(at..at + 2)?.try_into().ok()?))
}
fn u32_at(b: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_le_bytes(b.get(at..at + 4)?.try_into().ok()?))
}
fn u64_at(b: &[u8], at: usize) -> Option<u64> {
    Some(u64::from_le_bytes(b.get(at..at + 8)?.try_into().ok()?))
}

fn c_string(b: &[u8], at: &mut usize) -> Option<String> {
    let end = *at + b.get(*at..)?.iter().position(|&c| c == 0)?;
    let text = String::from_utf8_lossy(&b[*at..end]).into_owned();
    *at = end + 1;
    Some(text)
}

/// A file in a Respawn VPK: its path, archive and chunks
/// (offset, compressed size, uncompressed size).
pub struct VpkEntry {
    pub path: String,
    pub archive: u16,
    pub chunks: Vec<(u64, u64, u64)>,
}

/// The files a Respawn VPK directory (`*_dir.vpk`, version 2.3) lists.
pub fn vpk_entries(dir: &[u8]) -> Option<Vec<VpkEntry>> {
    if u32_at(dir, 0)? != 0x55aa_1234 {
        return None;
    }
    let mut at = 16;
    let mut entries = Vec::new();
    loop {
        let extension = c_string(dir, &mut at)?;
        if extension.is_empty() {
            break;
        }
        loop {
            let folder = c_string(dir, &mut at)?;
            if folder.is_empty() {
                break;
            }
            loop {
                let name = c_string(dir, &mut at)?;
                if name.is_empty() {
                    break;
                }
                let archive = u16_at(dir, at + 6)?;
                at += 8;
                let mut chunks = Vec::new();
                loop {
                    let offset = u64_at(dir, at + 6)?;
                    let compressed = u64_at(dir, at + 14)?;
                    let size = u64_at(dir, at + 22)?;
                    chunks.push((offset, compressed, size));
                    let terminator = u16_at(dir, at + 30)?;
                    at += 32;
                    if terminator == 0xffff {
                        break;
                    }
                }
                let folder = folder.trim().trim_matches('/');
                let path = if folder.is_empty() { format!("{name}.{extension}") } else { format!("{folder}/{name}.{extension}") };
                entries.push(VpkEntry { path, archive, chunks });
            }
        }
    }
    Some(entries)
}

/// "englishclient_mp_x.bsp.pak000_dir.vpk" -> "client_mp_x.bsp.pak000_003.vpk".
fn archive_name(dir_name: &str, archive: u16) -> Option<String> {
    let stem = dir_name.strip_suffix("_dir.vpk")?;
    let stem = stem.split_once("client_").map_or(stem.to_string(), |(_, rest)| format!("client_{rest}"));
    Some(format!("{stem}_{archive:03}.vpk"))
}

/// A VPK file's bytes, when it is stored uncompressed (VMTs are).
fn read_entry(vpk_dir: &Path, dir_name: &str, entry: &VpkEntry) -> Option<Vec<u8>> {
    use std::io::{Read, Seek, SeekFrom};
    let archive = vpk_dir.join(archive_name(dir_name, entry.archive)?);
    let mut file = fs::File::open(archive).ok()?;
    let mut data = Vec::new();
    for &(offset, compressed, size) in &entry.chunks {
        if compressed != size || size > 1 << 20 {
            return None;
        }
        file.seek(SeekFrom::Start(offset)).ok()?;
        let mut chunk = vec![0u8; size as usize];
        file.read_exact(&mut chunk).ok()?;
        data.extend(chunk);
    }
    Some(data)
}

fn is_safe(path: &str) -> bool {
    !path.contains("..") && !path.contains(':') && !path.starts_with('/') && !path.starts_with('\\')
}

fn loose_vmts(folder: &Path, out: &mut Vec<PathBuf>) {
    let Ok(entries) = fs::read_dir(folder) else { return };
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_dir() {
            loose_vmts(&path, out);
        } else if path.extension().is_some_and(|e| e.eq_ignore_ascii_case("vmt")) {
            out.push(path);
        }
    }
}

/// Overrides a mod's Water materials (in its VPKs or loose) with `REFRACT_WATER`.
/// Returns the materials changed, as paths below mod/.
pub fn override_water(mod_folder: &Path) -> Result<Vec<String>, String> {
    let mut changed = Vec::new();
    let mod_dir = mod_folder.join("mod");
    let mut loose = Vec::new();
    loose_vmts(&mod_dir.join("materials"), &mut loose);
    for path in loose {
        let Ok(text) = fs::read_to_string(&path) else { continue };
        if is_water_vmt(&text) {
            fs::write(&path, REFRACT_WATER).map_err(|e| format!("Could not write {}: {e}", path.display()))?;
            let shown = path.strip_prefix(&mod_dir).unwrap_or(&path).to_string_lossy().replace('\\', "/");
            changed.push(shown);
        }
    }
    let vpk_dir = mod_folder.join("vpk");
    let Ok(files) = fs::read_dir(&vpk_dir) else { return Ok(changed) };
    for file in files.flatten() {
        let dir_name = file.file_name().to_string_lossy().into_owned();
        if !dir_name.to_ascii_lowercase().ends_with("_dir.vpk") {
            continue;
        }
        let Ok(dir) = fs::read(file.path()) else { continue };
        let Some(entries) = vpk_entries(&dir) else { continue };
        for entry in entries.iter().filter(|e| e.path.to_ascii_lowercase().ends_with(".vmt")) {
            let path = entry.path.to_ascii_lowercase().replace('\\', "/");
            if !path.starts_with("materials/") || !is_safe(&path) {
                continue;
            }
            let target = mod_dir.join(&path);
            if target.exists() {
                continue; // the mod's own loose file wins, as above
            }
            let Some(data) = read_entry(&vpk_dir, &dir_name, entry) else { continue };
            if !is_water_vmt(&String::from_utf8_lossy(&data)) {
                continue;
            }
            if let Some(parent) = target.parent() {
                fs::create_dir_all(parent).map_err(|e| format!("Could not create {}: {e}", parent.display()))?;
            }
            fs::write(&target, REFRACT_WATER).map_err(|e| format!("Could not write {}: {e}", target.display()))?;
            changed.push(path);
        }
    }
    Ok(changed)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn finds_the_water_shader() {
        assert!(is_water_vmt("Water\n{\n}"));
        assert!(is_water_vmt("\u{feff}// comment\n\"water\"\n{}"));
        assert!(!is_water_vmt("\"UnlitTexture\"\n{ \"$surfaceprop\" \"water\" }"));
        assert!(!is_water_vmt("WaterfallGeneric {}"));
        assert!(!is_water_vmt(""));
    }

    #[test]
    fn names_archives() {
        assert_eq!(
            archive_name("englishclient_mp_tf1_swampland.bsp.pak000_dir.vpk", 0).as_deref(),
            Some("client_mp_tf1_swampland.bsp.pak000_000.vpk")
        );
        assert_eq!(archive_name("client_mp_x.bsp.pak000_dir.vpk", 12).as_deref(), Some("client_mp_x.bsp.pak000_012.vpk"));
    }

    /// A Respawn VPK with two files, one a Water material, stored uncompressed.
    fn write_vpk(dir: &Path, files: &[(&str, &str, &str, &[u8])]) {
        let mut tree = Vec::new();
        let mut data = Vec::new();
        for (extension, folder, name, bytes) in files {
            for part in [*extension, *folder, *name] {
                tree.extend(part.as_bytes());
                tree.push(0);
            }
            tree.extend(0u32.to_le_bytes()); // crc
            tree.extend(0u16.to_le_bytes()); // preload
            tree.extend(0u16.to_le_bytes()); // archive
            tree.extend(0x101u32.to_le_bytes()); // load flags
            tree.extend(0u16.to_le_bytes()); // texture flags
            tree.extend((data.len() as u64).to_le_bytes());
            tree.extend((bytes.len() as u64).to_le_bytes());
            tree.extend((bytes.len() as u64).to_le_bytes());
            tree.extend(0xffffu16.to_le_bytes());
            tree.extend([0, 0]); // end of names, end of folders
            data.extend(*bytes);
        }
        tree.push(0); // end of extensions
        let mut header = Vec::new();
        header.extend(0x55aa_1234u32.to_le_bytes());
        header.extend(2u16.to_le_bytes());
        header.extend(3u16.to_le_bytes());
        header.extend((tree.len() as u32).to_le_bytes());
        header.extend(0u32.to_le_bytes());
        header.extend(tree);
        fs::write(dir.join("englishclient_mp_test.bsp.pak000_dir.vpk"), header).unwrap();
        fs::write(dir.join("client_mp_test.bsp.pak000_000.vpk"), data).unwrap();
    }

    #[test]
    fn overrides_water_in_vpks_and_loose_files() {
        let root = std::env::temp_dir().join(format!("ps4-northstar-water-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        fs::create_dir_all(root.join("vpk")).unwrap();
        fs::create_dir_all(root.join("mod/materials/loose")).unwrap();
        write_vpk(
            &root.join("vpk"),
            &[
                ("vmt", "materials/world/water", "swamp", b"Water\n{\n\t$abovewater 1\n}\n"),
                ("vmt", "materials/world/rock", "rock", b"\"LightmappedGeneric\" {}"),
            ],
        );
        fs::write(root.join("mod/materials/loose/pond.vmt"), "\"Water\" {}").unwrap();
        fs::write(root.join("mod/materials/loose/sign.vmt"), "\"UnlitTexture\" {}").unwrap();
        let mut changed = override_water(&root).unwrap();
        changed.sort();
        assert_eq!(changed, ["materials/loose/pond.vmt", "materials/world/water/swamp.vmt"]);
        assert_eq!(fs::read_to_string(root.join("mod/materials/world/water/swamp.vmt")).unwrap(), REFRACT_WATER);
        assert_eq!(fs::read_to_string(root.join("mod/materials/loose/pond.vmt")).unwrap(), REFRACT_WATER);
        assert!(!root.join("mod/materials/world/rock/rock.vmt").exists());
        assert_eq!(fs::read_to_string(root.join("mod/materials/loose/sign.vmt")).unwrap(), "\"UnlitTexture\" {}");
        // Running again changes nothing more.
        assert!(override_water(&root).unwrap().is_empty());
        let _ = fs::remove_dir_all(&root);
    }
}
