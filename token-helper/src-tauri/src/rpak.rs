//! Converts a mod's PC RPaks for the PS4, with the runtime's own converter
//! (native/rpak_bridge.cpp). It works like scripts/Convert-NorthstarModRpaks.ps1:
//! each RPak is converted on its own, together with the STARPaks it names;
//! a STARPak shared by several RPaks must come out the same from each, or
//! none of them is changed. A pak the converter can't handle (a compressed or
//! patch RPak, for example) is left as it is, and the game refuses to load it.

use std::collections::BTreeMap;
use std::ffi::{c_char, c_void};
use std::fs;
use std::path::Path;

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
}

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
        let end = error.iter().position(|&b| b == 0).unwrap_or(error.len());
        return Err(String::from_utf8_lossy(&error[..end]).into_owned());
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
    /// RPaks left as they were, with the reason.
    pub skipped: Vec<(String, String)>,
}

fn basename(path: &str) -> &str {
    path.rsplit(['/', '\\']).next().unwrap_or(path)
}

/// Converts every RPak in `<mod>/paks` in place.
pub fn convert_mod(mod_folder: &Path) -> Result<Report, String> {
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
        let data = fs::read(paks.join(name)).map_err(|e| format!("Could not read {name}: {e}"))?;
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
