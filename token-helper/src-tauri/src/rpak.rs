//! Converts a mod's PC RPaks for the PS4, with the runtime's own converter
//! (native/rpak_bridge.cpp). It works like scripts/Convert-NorthstarModRpaks.ps1:
//! each RPak is converted on its own, together with the STARPaks it names;
//! a STARPak shared by several RPaks must come out the same from each, or
//! none of them is changed. A pak the converter can't handle (a compressed or
//! patch RPak, for example) is left as it is, and the game refuses to load it.
//!
//! A pak with PC shaders (a TF1 map port's patch pak) first gets the PS4
//! game's own compiled shaders, read from the player's PS4 game files
//! (launcher/include/northstar_ps4/rpak_shader_transplant.h).

use std::collections::BTreeMap;
use std::ffi::{c_char, c_void};
use std::fs;
use std::path::{Path, PathBuf};

extern "C" {
    fn ns_rpak_starpak_refs(rpak: *const u8, size: usize, out: *mut c_char, capacity: usize) -> i64;
    fn ns_rpak_convert(
        rpak: *const u8,
        size: usize,
        starpaks: *const *const u8,
        sizes: *const usize,
        count: usize,
        error: *mut c_char,
        error_capacity: usize,
    ) -> *mut c_void;
    fn ns_rpak_output(handle: *mut c_void, index: i64, data: *mut *const u8) -> usize;
    fn ns_rpak_free(handle: *mut c_void);
    fn ns_rpak_pc_shaders(rpak: *const u8, size: usize) -> i64;
    fn ns_ps4_index_new() -> *mut c_void;
    fn ns_ps4_index_add(index: *mut c_void, name: *const c_char, pak: *const u8, size: usize) -> bool;
    fn ns_ps4_index_text(index: *mut c_void, out: *mut c_char, capacity: usize) -> i64;
    fn ns_ps4_index_free(index: *mut c_void);
    fn ns_rpak_transplant_shaders(
        rpak: *const u8,
        size: usize,
        index_text: *const c_char,
        index_size: usize,
        paks_dir: *const c_char,
        error: *mut c_char,
        error_capacity: usize,
    ) -> *mut c_void;
}

/// How many of an RPak's shaders hold PC bytecode (0 for one it can't read).
pub fn pc_shaders(rpak: &[u8]) -> usize {
    let count = unsafe { ns_rpak_pc_shaders(rpak.as_ptr(), rpak.len()) };
    count.max(0) as usize
}

/// The PS4 game's paks folder (r2/paks/PS4) for a folder the player chose:
/// the game folder itself, or its r2, r2/paks or r2/paks/PS4 folder. The PC
/// game's paks (r2/paks/Win64) don't count: their shaders are the PC ones.
pub fn ps4_paks_dir(folder: &Path) -> Option<PathBuf> {
    [
        folder.join("r2").join("paks").join("PS4"),
        folder.join("paks").join("PS4"),
        folder.join("PS4"),
        folder.to_path_buf(),
    ]
    .into_iter()
    .find(|dir| {
        dir.file_name().is_some_and(|n| n.eq_ignore_ascii_case("PS4")) && dir.join("common.rpak").is_file()
    })
}

fn error_text(error: &[u8]) -> String {
    let end = error.iter().position(|&b| b == 0).unwrap_or(error.len());
    String::from_utf8_lossy(&error[..end]).into_owned()
}

/// An index of the PS4 game's shader sets, built from its paks the first time
/// (it reads all of them, about a minute) and kept in `cache` after that.
pub fn shader_index(paks: &Path, cache: &Path, progress: &dyn Fn(String)) -> Result<String, String> {
    let mut files: Vec<(String, u64)> = fs::read_dir(paks)
        .map_err(|e| format!("Could not read {}: {e}", paks.display()))?
        .flatten()
        .filter(|e| e.path().is_file())
        .filter_map(|e| {
            let name = e.file_name().to_string_lossy().into_owned();
            let size = e.metadata().ok()?.len();
            name.to_ascii_lowercase().ends_with(".rpak").then_some((name, size))
        })
        .collect();
    files.sort();
    let total: u64 = files.iter().map(|f| f.1).sum();
    let key = format!("# ps4-shader-index 1 {} {} {}\n", files.len(), total, paks.display());
    if let Ok(text) = fs::read_to_string(cache) {
        if let Some(rest) = text.strip_prefix(&key) {
            return Ok(rest.to_string());
        }
    }
    let index = unsafe { ns_ps4_index_new() };
    if index.is_null() {
        return Err("out of memory".into());
    }
    let result = (|| {
        for (n, (name, _)) in files.iter().enumerate() {
            if n % 100 == 0 {
                progress(format!("Reading the PS4 game's shaders ({} of {} paks)...", n, files.len()));
            }
            let Ok(data) = fs::read(paks.join(name)) else { continue };
            let Ok(c_name) = std::ffi::CString::new(name.as_str()) else { continue };
            // A pak that isn't a v7 RPak is skipped; the others still count.
            unsafe { ns_ps4_index_add(index, c_name.as_ptr(), data.as_ptr(), data.len()) };
        }
        let needed = unsafe { ns_ps4_index_text(index, std::ptr::null_mut(), 0) };
        if needed <= 0 {
            return Err("no shaders were found in the PS4 game files".to_string());
        }
        let mut buffer = vec![0u8; needed as usize];
        unsafe { ns_ps4_index_text(index, buffer.as_mut_ptr() as *mut c_char, buffer.len()) };
        Ok(String::from_utf8_lossy(&buffer).into_owned())
    })();
    unsafe { ns_ps4_index_free(index) };
    let text = result?;
    if !text.lines().any(|l| l.starts_with("S ")) {
        return Err(format!("{} has no shader sets: is it the PS4 game's r2\\paks\\PS4 folder?", paks.display()));
    }
    if let Some(parent) = cache.parent() {
        let _ = fs::create_dir_all(parent);
    }
    let _ = fs::write(cache, format!("{key}{text}"));
    Ok(text)
}

/// Gives an RPak's PC shaders the PS4 game's own, from the paks in `paks`.
pub fn transplant_shaders(rpak: &[u8], index: &str, paks: &Path) -> Result<Vec<u8>, String> {
    let dir = std::ffi::CString::new(paks.to_string_lossy().as_bytes()).map_err(|_| "bad folder name".to_string())?;
    let mut error = vec![0u8; 512];
    let handle = unsafe {
        ns_rpak_transplant_shaders(
            rpak.as_ptr(),
            rpak.len(),
            index.as_ptr() as *const c_char,
            index.len(),
            dir.as_ptr(),
            error.as_mut_ptr() as *mut c_char,
            error.len(),
        )
    };
    if handle.is_null() {
        return Err(error_text(&error));
    }
    let mut data: *const u8 = std::ptr::null();
    let size = unsafe { ns_rpak_output(handle, -1, &mut data) };
    let bytes = if data.is_null() { Vec::new() } else { unsafe { std::slice::from_raw_parts(data, size) }.to_vec() };
    unsafe { ns_rpak_free(handle) };
    Ok(bytes)
}

/// Where a pak with PC shaders gets the PS4 game's: the game's paks folder
/// and its shader index (`shader_index`), or why there are none.
pub type Ps4Shaders<'a> = dyn FnMut() -> Result<(PathBuf, String), String> + 'a;

/// The STARPak paths an RPak names, or None when it can't be read.
pub fn starpak_references(rpak: &[u8]) -> Option<Vec<String>> {
    let needed = unsafe { ns_rpak_starpak_refs(rpak.as_ptr(), rpak.len(), std::ptr::null_mut(), 0) };
    if needed < 0 {
        return None;
    }
    let mut buffer = vec![0u8; needed as usize];
    let written =
        unsafe { ns_rpak_starpak_refs(rpak.as_ptr(), rpak.len(), buffer.as_mut_ptr() as *mut c_char, buffer.len()) };
    if written != needed {
        return None;
    }
    let text = String::from_utf8_lossy(&buffer);
    Some(text.lines().map(str::to_string).collect())
}

/// An RPak and its STARPaks after conversion: the RPak, then each STARPak
/// (None for one that wasn't given).
pub struct Converted {
    pub rpak: Vec<u8>,
    pub starpaks: Vec<Option<Vec<u8>>>,
}

pub fn convert(rpak: &[u8], starpaks: &[Option<Vec<u8>>]) -> Result<Converted, String> {
    let pointers: Vec<*const u8> =
        starpaks.iter().map(|s| s.as_ref().map_or(std::ptr::null(), |d| d.as_ptr())).collect();
    let sizes: Vec<usize> = starpaks.iter().map(|s| s.as_ref().map_or(0, |d| d.len())).collect();
    let mut error = vec![0u8; 512];
    let handle = unsafe {
        ns_rpak_convert(
            rpak.as_ptr(),
            rpak.len(),
            pointers.as_ptr(),
            sizes.as_ptr(),
            starpaks.len(),
            error.as_mut_ptr() as *mut c_char,
            error.len(),
        )
    };
    if handle.is_null() {
        return Err(error_text(&error));
    }
    let output = |index: i64| -> Vec<u8> {
        let mut data: *const u8 = std::ptr::null();
        let size = unsafe { ns_rpak_output(handle, index, &mut data) };
        if data.is_null() || size == 0 {
            Vec::new()
        } else {
            unsafe { std::slice::from_raw_parts(data, size) }.to_vec()
        }
    };
    let converted = Converted {
        rpak: output(-1),
        starpaks: (0..starpaks.len())
            .map(|i| if starpaks[i].is_some() { Some(output(i as i64)) } else { None })
            .collect(),
    };
    unsafe { ns_rpak_free(handle) };
    Ok(converted)
}

/// What converting one mod's paks did.
#[derive(Debug, Default)]
pub struct Report {
    pub converted: Vec<String>,
    /// RPaks whose PC shaders were given the PS4 game's.
    pub shaders: Vec<String>,
    /// RPaks left as they were, with the reason.
    pub skipped: Vec<(String, String)>,
}

fn basename(path: &str) -> &str {
    path.rsplit(['/', '\\']).next().unwrap_or(path)
}

/// Converts every RPak in `<mod>/paks` in place. `ps4_shaders` is asked for
/// the PS4 game's shaders only when a pak has PC ones.
pub fn convert_mod(mod_folder: &Path, ps4_shaders: &mut Ps4Shaders) -> Result<Report, String> {
    let paks = mod_folder.join("paks");
    let mut report = Report::default();
    let Ok(entries) = fs::read_dir(&paks) else { return Ok(report) };
    let mut rpaks: Vec<String> = entries
        .flatten()
        .filter(|e| e.path().is_file())
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|name| name.to_ascii_lowercase().ends_with(".rpak"))
        .collect();
    rpaks.sort();

    // Everything to write, by file name, checked for conflicts before any is.
    let mut outputs: BTreeMap<String, Vec<u8>> = BTreeMap::new();
    let mut shared_conflict = None;
    for name in &rpaks {
        let mut data = fs::read(paks.join(name)).map_err(|e| format!("Could not read {name}: {e}"))?;
        if pc_shaders(&data) > 0 {
            match ps4_shaders().and_then(|(dir, index)| transplant_shaders(&data, &index, &dir)) {
                Ok(bytes) => {
                    data = bytes;
                    report.shaders.push(name.clone());
                }
                Err(reason) => {
                    report.skipped.push((name.clone(), format!("its PC shaders couldn't be swapped for the PS4's: {reason}")));
                    continue;
                }
            }
        }
        let Some(references) = starpak_references(&data) else {
            report.skipped.push((name.clone(), "it isn't an RPak the converter can read".into()));
            continue;
        };
        let names: Vec<String> = references.iter().map(|r| basename(r).to_string()).collect();
        if names.iter().any(|n| n.is_empty() || n.contains("..")) {
            report.skipped.push((name.clone(), "it names a STARPak outside the mod".into()));
            continue;
        }
        let starpaks: Vec<Option<Vec<u8>>> = names.iter().map(|n| fs::read(paks.join(n)).ok()).collect();
        let converted = match convert(&data, &starpaks) {
            Ok(converted) => converted,
            Err(reason) => {
                report.skipped.push((name.clone(), reason));
                continue;
            }
        };
        let mut mine = vec![(name.clone(), converted.rpak)];
        for (n, bytes) in names.iter().zip(converted.starpaks) {
            if let Some(bytes) = bytes {
                mine.push((n.clone(), bytes));
            }
        }
        for (file, bytes) in mine {
            match outputs.get(&file) {
                Some(existing) if *existing != bytes => shared_conflict = Some(file),
                Some(_) => {}
                None => {
                    outputs.insert(file, bytes);
                }
            }
        }
        report.converted.push(name.clone());
    }
    if let Some(file) = shared_conflict {
        return Err(format!(
            "Two of its RPaks need different conversions of {file}, so its paks were left unconverted."
        ));
    }
    for (file, bytes) in outputs {
        fs::write(paks.join(&file), bytes).map_err(|e| format!("Could not write {file}: {e}"))?;
    }
    Ok(report)
}
