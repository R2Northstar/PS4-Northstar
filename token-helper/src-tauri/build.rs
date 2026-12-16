fn main() {
    // The runtime's RPak converter, for mods downloaded from Thunderstore (src/rpak.rs).
    let include = "../../launcher/include";
    cc::Build::new()
        .cpp(true)
        .std("c++17")
        .include(include)
        .include("native")
        .file("native/rpak_bridge.cpp")
        // GPL-3.0, from LegionPlus: see native/LICENSE-GPL-3.0.txt and THIRD_PARTY_NOTICES.md.
        .file("native/rtech_decompress.cpp")
        .warnings(false)
        .compile("rpak_bridge");
    println!("cargo:rerun-if-changed=native/rpak_bridge.cpp");
    println!("cargo:rerun-if-changed=native/rtech_decompress.cpp");
    println!("cargo:rerun-if-changed=native/rtech_decompress.h");
    println!("cargo:rerun-if-changed={include}/northstar_ps4/rpak_shader_transplant.h");
    println!("cargo:rerun-if-changed={include}/northstar_ps4/rpak_texture_converter.h");
    println!("cargo:rerun-if-changed={include}/northstar_ps4/mod_rpaks.h");
    println!("cargo:rerun-if-changed={include}/northstar_ps4/mod_catalog.h");
    println!("cargo:rerun-if-changed={include}/northstar_ps4/json_text.h");
    tauri_build::build()
}
