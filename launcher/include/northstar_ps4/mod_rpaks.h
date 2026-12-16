#pragma once
#include "json_text.h"
#include "mod_catalog.h"
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// Northstar mod rpaks: `<mod>/paks/*.rpak` plus a `paks/rpak.json` saying when
// each one loads.
//
// PC's rules, from ModManager's rpak block and PakLoadManager:
//   - `Preload[<pak>] == true`  -> load it early, before the engine's own pak.
//   - else `Postload[<pak>]`    -> a vanilla pak name; load ours right after
//                                  that one loads.
//   - else `<pak>: "<regex>"`   -> legacy map-name regex, deprecated upstream.
// Only one method applies per pak, in that order, so a pak listed under both
// Preload and Postload preloads and the Postload entry is ignored.
//
// Two more, applied to the engine's own requests (PC's LoadPakAsync hook):
//   - `Aliases[<pak>] = <other>` -> a request for <pak> loads <other> instead
//     (custom maps use it to load a campaign map's pak, e.g. "mp_s2s.rpak":
//     "sp_s2s.rpak"). The enabled mod with the highest priority wins.
//   - a request for a pak the game does not have loads an enabled mod's pak
//     of that file name (PC's FixupPakPath), even one with no load rule; that
//     is how a custom map ships its own paks.
//
// Mod rpaks are texture and material archives in practice: both of the ones
// Northstar.Custom ships hold only `txtr` and `matl` assets and no models.
namespace northstar::ps4::mods {

enum class RpakLoadKind { None, Preload, Postload };

struct RpakRule {
    std::string pak;    // file name, e.g. "northstarEventModels.rpak"
    std::string after;  // the vanilla pak it follows, when Postload
    RpakLoadKind kind = RpakLoadKind::None;
};

// PC parses rpak.json with RapidJSON's comment and trailing-comma flags. The
// strict parser here would reject both, so they are blanked first - outside
// strings, so a comma or a `//` inside a value is left alone.
inline std::string RelaxJsonToStrict(const char* config) {
    std::string text;
    if (!config) return text;
    for (const char* p = config; *p;) {
        if (*p == '"') {
            const char* end = JsonSkipString(p);
            if (!end || end == p) { text += *p++; continue; }
            text.append(p, end);
            p = end;
        } else if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n') ++p;
            text += ' ';
        } else if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) ++p;
            if (!*p) break;
            p += 2;
            text += ' ';
        } else {
            text += *p++;
        }
    }
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '"') {
            const char* end = JsonSkipString(text.c_str() + i);
            if (!end) break;
            i = static_cast<std::size_t>(end - text.c_str());
            continue;
        }
        if (text[i] == ',') {
            const char next = *JsonTextSkipWs(text.c_str() + i + 1);
            if (next == '}' || next == ']') text[i] = ' ';
        }
        ++i;
    }
    return text;
}

// Collects the Preload and Postload members. Anything else in the file, such
// as Aliases or a legacy regex entry, is skipped rather than treated as an
// error, matching PC's member-at-a-time reading.
struct RpakConfigVisitor {
    int depth = 0;
    int section = 0;  // 1 = Preload, 2 = Postload, 3 = Aliases
    std::string pending;
    std::vector<std::pair<std::string, bool>> preload;
    std::vector<std::pair<std::string, std::string>> postload;
    std::vector<std::pair<std::string, std::string>> aliases;

    bool OnObjectBegin() { ++depth; return true; }
    bool OnObjectEnd() {
        --depth;
        if (depth <= 1) section = 0;
        pending.clear();
        return true;
    }
    bool OnArrayBegin() { ++depth; return true; }
    bool OnArrayEnd() { --depth; return true; }
    bool OnKey(const char* key, std::size_t size) {
        const std::string name(key, size);
        if (depth == 1) {
            section = name == "Preload" ? 1 : name == "Postload" ? 2 : name == "Aliases" ? 3 : 0;
            pending.clear();
        } else if (depth == 2 && section != 0) {
            pending = name;
        }
        return true;
    }
    bool OnBool(bool value) {
        if (depth == 2 && section == 1 && !pending.empty()) preload.emplace_back(pending, value);
        pending.clear();
        return true;
    }
    bool OnString(const char* text, std::size_t size) {
        if (depth == 2 && section == 2 && !pending.empty())
            postload.emplace_back(pending, std::string(text, size));
        if (depth == 2 && section == 3 && !pending.empty())
            aliases.emplace_back(pending, std::string(text, size));
        pending.clear();
        return true;
    }
    bool OnNull() { pending.clear(); return true; }
    bool OnInteger(int) { return OnNull(); }
    bool OnFloat(float) { return OnNull(); }
};

inline bool IsRpakFileName(const char* name) {
    if (!name || std::strchr(name, '/') || std::strchr(name, '\\') || std::strchr(name, ':')) return false;
    const std::string text(name);
    if (text.find("..") != std::string::npos) return false;
    const std::string suffix(".rpak");
    return text.size() > suffix.size() &&
        !text.compare(text.size() - suffix.size(), suffix.size(), suffix);
}

// Decides how one pak loads. An absent or malformed config leaves every pak
// with no rule, which is PC's behaviour too: it warns and the pak stays
// unloaded rather than being loaded at a guessed time.
inline RpakRule ResolveRpakRule(const std::string& pak, const char* config, bool& configUsable) {
    RpakRule rule;
    rule.pak = pak;
    configUsable = false;
    if (!config) return rule;
    const std::string text = RelaxJsonToStrict(config);
    if (*JsonTextSkipWs(text.c_str()) != '{') return rule;
    RpakConfigVisitor visitor;
    if (!JsonParse(text.c_str(), visitor).ok) return rule;
    configUsable = true;
    for (const auto& entry : visitor.preload) {
        if (entry.first == pak && entry.second) {
            rule.kind = RpakLoadKind::Preload;
            return rule;
        }
    }
    for (const auto& entry : visitor.postload) {
        if (entry.first == pak && !entry.second.empty()) {
            rule.kind = RpakLoadKind::Postload;
            rule.after = entry.second;
            return rule;
        }
    }
    return rule;
}

struct RpakAlias {
    std::string from, to;
};
struct RpakByName {
    std::string name, path;  // file name, and the path to request it by
};

// A mod's Aliases, in file order. Both names must be bare .rpak file names:
// the engine resolves the target under its own paks directory, or the
// request falls through to a mod pak of that name (ResolveRpakRequest).
inline bool ParseRpakAliases(const char* config, std::vector<RpakAlias>& aliases) {
    aliases.clear();
    if (!config) return false;
    const std::string text = RelaxJsonToStrict(config);
    if (*JsonTextSkipWs(text.c_str()) != '{') return false;
    RpakConfigVisitor visitor;
    if (!JsonParse(text.c_str(), visitor).ok) return false;
    for (const auto& alias : visitor.aliases)
        if (IsRpakFileName(alias.first.c_str()) && IsRpakFileName(alias.second.c_str()))
            aliases.push_back({alias.first, alias.second});
    return true;
}

// What an engine pak request should load, following PC's LoadPakAsync hook:
// the alias of the highest-priority mod (`aliases` is in ascending priority,
// so the last match wins), then, when the game has no pak of that name, the
// first mod pak with that file name. Returns `requested` unchanged otherwise.
// `vanillaHas` (a file check) runs only when a mod has a pak of that name.
template <typename VanillaHas>
inline std::string ResolveRpakRequest(const std::string& requested, const std::vector<RpakAlias>& aliases,
    const std::vector<RpakByName>& modPaks, VanillaHas&& vanillaHas) {
    std::string result = requested;
    for (auto it = aliases.rbegin(); it != aliases.rend(); ++it) {
        if (it->from == requested) {
            result = it->to;
            break;
        }
    }
    if (!IsRpakFileName(result.c_str())) return result;
    for (const auto& pak : modPaks)
        if (pak.name == result) return vanillaHas(result) ? result : pak.path;
    return result;
}

// The pak worker has a `/app0/r2/paks/PS4/%s` format string, but it is not
// applied on the path a load request actually takes: a relative name went to
// the filesystem verbatim and the open failed on the literal
// `../../../R2Northstar/...`. An absolute path is opened as given, so mod paks
// are requested by their full path, under the mod's directory.
inline std::string ModRpakRequestPath(const std::string& modDirectory, const std::string& pak) {
    return modDirectory + "/paks/" + pak;
}

// The engine asks for paks by bare name, but compare on the basename so a
// request carrying a directory still matches.
inline bool RpakNameMatches(const std::string& expected, const char* requested) {
    if (!requested || expected.empty()) return false;
    const char* base = requested;
    for (const char* p = requested; *p; ++p)
        if (*p == '/' || *p == '\\') base = p + 1;
    return expected == base;
}

// RPak v7 keeps its NUL-separated streamed-pak names immediately after the
// 0x58-byte header. Northstar records these at discovery time because the
// later stream open does not identify which RPak caused it.
inline bool ParseRpakStarpakReferences(const void* bytes, std::size_t size,
    std::vector<std::string>& references) {
    references.clear();
    if (!bytes || size < 0x58) return false;
    const auto* data = static_cast<const std::uint8_t*>(bytes);
    if (std::memcmp(data, "RPak", 4) != 0 || data[4] != 7) return false;
    const std::size_t referenceSize =
        static_cast<std::size_t>(data[0x38]) |
        (static_cast<std::size_t>(data[0x39]) << 8);
    if (referenceSize > size - 0x58) return false;
    std::size_t begin = 0;
    for (std::size_t i = 0; i < referenceSize; ++i) {
        if (data[0x58 + i] != 0) continue;
        if (i > begin) {
            const std::string path(reinterpret_cast<const char*>(data + 0x58 + begin), i - begin);
            // Stream paths are relative to r2. Refuse absolute paths and
            // traversal before they can become a filesystem redirect.
            if (path[0] == '/' || path[0] == '\\' || path.find(':') != std::string::npos ||
                path.find("..") != std::string::npos) return false;
            references.push_back(path);
        }
        begin = i + 1;
    }
    return begin == referenceSize;
}

struct RpakTexturePlatforms {
    std::size_t textures = 0;
    std::size_t pc = 0;
    std::size_t ps4 = 0;
    std::size_t other = 0;
    std::size_t materials = 0;   // 'matl' assets
    std::size_t datatables = 0;  // 'dtbl' assets
    std::size_t shaders = 0;     // 'shdr' assets holding PC (DXBC) bytecode
};

// A shader ('shdr') holds compiled bytecode; a shader set ('shds') names a
// vertex and a pixel shader. PC bytecode is DXBC, which the PS4's GPU cannot
// run: materialsystem_ps4 fails parsing it ("shaderBinarySize ... is not
// sufficient") and the game aborts. TF1 map ports ship PC shaders in their
// patch paks. A pak whose shaders hold the PS4 game's own compiled bytecode
// (copied in for the same uber-shader variant) loads and renders.
constexpr std::uint32_t kRpakShaderType = static_cast<std::uint32_t>('s') | (static_cast<std::uint32_t>('h') << 8) |
    (static_cast<std::uint32_t>('d') << 16) | (static_cast<std::uint32_t>('r') << 24);
inline bool IsRpakShaderType(std::uint32_t type) {
    constexpr std::uint32_t kShaderSet = static_cast<std::uint32_t>('s') | (static_cast<std::uint32_t>('h') << 8) |
        (static_cast<std::uint32_t>('d') << 16) | (static_cast<std::uint32_t>('s') << 24);
    return type == kRpakShaderType || type == kShaderSet;
}

// Loadable on PS4: every texture is in the PS4 layout, and there is at least
// one texture, material or datatable. A materials-only pak is common (a
// skin's materials beside a "_preload" pak holding its textures); materials
// need no conversion (Northstar.Custom's render on PS4). Datatables (dtbl v0)
// have the same 0x20-byte header and column layout in the PS4 game's own
// common.rpak. Shaders with PC (DXBC) bytecode are refused; other asset
// types are not checked here, as before.
inline bool IsSupportedPs4TextureRpak(const RpakTexturePlatforms& platforms) {
    return (platforms.textures != 0 || platforms.materials != 0 || platforms.datatables != 0) &&
        platforms.ps4 == platforms.textures && platforms.pc == 0 && platforms.other == 0 &&
        platforms.shaders == 0;
}

// Header flags at +6. 0x100 marks a compressed pak. Bit 0 (HAS_MODULE in
// RePak's naming) makes the engine load a code module named after the pak
// from beside it: the PS4 game's ui.rpak loads ui(11).prx this way. RePak sets
// it on some datatable paks that ship no module. The runtime loads only paks
// with no flags set, so a mod cannot get a .prx run through a pak; the
// converter clears bit 0 (kRpakModuleFlag) in the paks it writes.
constexpr std::uint16_t kRpakModuleFlag = 0x1;

inline std::uint16_t RpakReadU16(const std::uint8_t* data) {
    return static_cast<std::uint16_t>(data[0]) |
        (static_cast<std::uint16_t>(data[1]) << 8);
}

inline std::uint32_t RpakReadU32(const std::uint8_t* data) {
    return static_cast<std::uint32_t>(data[0]) |
        (static_cast<std::uint32_t>(data[1]) << 8) |
        (static_cast<std::uint32_t>(data[2]) << 16) |
        (static_cast<std::uint32_t>(data[3]) << 24);
}

inline bool RpakAdvance(std::size_t& cursor, std::size_t count,
    std::size_t stride, std::size_t size) {
    if (cursor > size) return false;
    if (stride && count > (size - cursor) / stride) return false;
    cursor += count * stride;
    return true;
}

// Inspect an uncompressed Titanfall 2 v7 archive without following any of its
// pointers outside the file. Texture header byte +0x1c is the platform/layout
// marker written by RePak: 0 for PC linear blocks and 8 for PS4 Morton-swizzled
// blocks. Compressed and patch archives are deliberately refused; they need
// decoding/base-pak resolution before page pointers mean file offsets.
//
// `read(offset, destination, length)` returns false past the end. Only the
// header, the tables and one byte per texture header are read, so a large skin
// pack is never loaded whole: at boot the runtime cannot rely on a 20-60 MB
// allocation succeeding, and with exceptions off a failed one aborts the game.
template <typename Read>
inline bool InspectRpakTexturePlatformsWith(Read&& read, std::size_t size, RpakTexturePlatforms& result) {
    result = {};
    constexpr std::size_t kHeaderSize = 0x58;
    constexpr std::size_t kSlabSize = 16;
    constexpr std::size_t kPageSize = 12;
    constexpr std::size_t kPointerSize = 8;
    constexpr std::size_t kAssetSize = 72;
    constexpr std::size_t kMaxTableBytes = 16 * 1024 * 1024;
    constexpr std::uint32_t kTextureType =
        static_cast<std::uint32_t>('t') |
        (static_cast<std::uint32_t>('x') << 8) |
        (static_cast<std::uint32_t>('t') << 16) |
        (static_cast<std::uint32_t>('r') << 24);
    std::uint8_t header[kHeaderSize];
    if (size < kHeaderSize || !read(0, header, kHeaderSize)) return false;
    if (std::memcmp(header, "RPak", 4) != 0 || RpakReadU16(header + 4) != 7 ||
        RpakReadU16(header + 6) != 0 || RpakReadU16(header + 0x3e) != 0) return false;

    const std::size_t pathSize = RpakReadU16(header + 0x38);
    const std::size_t slabCount = RpakReadU16(header + 0x3a);
    const std::size_t pageCount = RpakReadU16(header + 0x3c);
    const std::size_t pointerCount = RpakReadU32(header + 0x40);
    const std::size_t assetCount = RpakReadU32(header + 0x44);
    const std::size_t usesCount = RpakReadU32(header + 0x48);
    const std::size_t dependentsCount = RpakReadU32(header + 0x4c);
    std::size_t cursor = kHeaderSize;
    if (!RpakAdvance(cursor, pathSize, 1, size) ||
        !RpakAdvance(cursor, slabCount, kSlabSize, size)) return false;
    const std::size_t pagesOffset = cursor;
    if (!RpakAdvance(cursor, pageCount, kPageSize, size) ||
        !RpakAdvance(cursor, pointerCount, kPointerSize, size)) return false;
    const std::size_t assetsOffset = cursor;
    if (!RpakAdvance(cursor, assetCount, kAssetSize, size) ||
        !RpakAdvance(cursor, usesCount, kPointerSize, size) ||
        !RpakAdvance(cursor, dependentsCount, 4, size)) return false;
    const std::size_t pageDataOffset = cursor;
    if (pageDataOffset > kMaxTableBytes) return false;
    std::vector<std::uint8_t> tables(pageDataOffset);
    if (!read(0, tables.data(), tables.size())) return false;
    const std::uint8_t* data = tables.data();

    std::vector<std::size_t> pageOffsets;
    pageOffsets.reserve(pageCount);
    std::size_t pageCursor = pageDataOffset;
    for (std::size_t i = 0; i < pageCount; ++i) {
        const std::size_t pageHeader = pagesOffset + i * kPageSize;
        const std::size_t pageBytes = RpakReadU32(data + pageHeader + 8);
        pageOffsets.push_back(pageCursor);
        if (!RpakAdvance(pageCursor, pageBytes, 1, size)) return false;
    }

    constexpr std::uint32_t kMaterialType =
        static_cast<std::uint32_t>('m') | (static_cast<std::uint32_t>('a') << 8) |
        (static_cast<std::uint32_t>('t') << 16) | (static_cast<std::uint32_t>('l') << 24);
    constexpr std::uint32_t kDatatableType =
        static_cast<std::uint32_t>('d') | (static_cast<std::uint32_t>('t') << 8) |
        (static_cast<std::uint32_t>('b') << 16) | (static_cast<std::uint32_t>('l') << 24);
    for (std::size_t i = 0; i < assetCount; ++i) {
        const std::size_t asset = assetsOffset + i * kAssetSize;
        const std::uint32_t type = RpakReadU32(data + asset + 68);
        if (type == kMaterialType) ++result.materials;
        if (type == kDatatableType) ++result.datatables;
        if (type == kRpakShaderType) {
            // A shader's CPU data starts with a page pointer to its first
            // bytecode blob. PC blobs are DXBC; the PS4's are not.
            const std::size_t cpuPage = RpakReadU32(data + asset + 24);
            const std::size_t cpuOffset = RpakReadU32(data + asset + 28);
            std::uint8_t pointer[8];
            std::uint8_t magic[4] = {};
            bool dxbc = true;
            if (cpuPage < pageCount && cpuOffset <= RpakReadU32(data + pagesOffset + cpuPage * kPageSize + 8) &&
                read(pageOffsets[cpuPage] + cpuOffset, pointer, sizeof(pointer))) {
                const std::size_t blobPage = RpakReadU32(pointer);
                const std::size_t blobOffset = RpakReadU32(pointer + 4);
                if (blobPage < pageCount && blobOffset < RpakReadU32(data + pagesOffset + blobPage * kPageSize + 8) &&
                    read(pageOffsets[blobPage] + blobOffset, magic, sizeof(magic)))
                    dxbc = std::memcmp(magic, "DXBC", 4) == 0;
            }
            if (dxbc) ++result.shaders;
        }
        if (type != kTextureType) continue;
        const std::size_t page = RpakReadU32(data + asset + 16);
        const std::size_t offset = RpakReadU32(data + asset + 20);
        const std::size_t headSize = RpakReadU32(data + asset + 60);
        if (page >= pageCount || headSize <= 0x1c) return false;
        const std::size_t pageBytes = RpakReadU32(data + pagesOffset + page * kPageSize + 8);
        if (offset > pageBytes || headSize > pageBytes - offset) return false;
        const std::size_t textureHeader = pageOffsets[page] + offset;
        if (textureHeader > size || headSize > size - textureHeader) return false;
        std::uint8_t platform = 0;
        if (!read(textureHeader + 0x1c, &platform, 1)) return false;
        ++result.textures;
        if (platform == 0) ++result.pc;
        else if (platform == 8) ++result.ps4;
        else ++result.other;
    }
    return true;
}

inline bool InspectRpakTexturePlatforms(const void* bytes, std::size_t size,
    RpakTexturePlatforms& result) {
    if (!bytes) {
        result = {};
        return false;
    }
    const auto* data = static_cast<const std::uint8_t*>(bytes);
    return InspectRpakTexturePlatformsWith(
        [&](std::size_t offset, void* destination, std::size_t length) {
            if (offset > size || length > size - offset) return false;
            std::memcpy(destination, data + offset, length);
            return true;
        },
        size, result);
}

inline std::string NormaliseRpakStreamPath(const char* path) {
    std::string result;
    if (!path) return result;
    for (const char* p = path; *p; ++p) {
        char c = *p == '\\' ? '/' : *p;
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        result += c;
    }
    constexpr const char* appPrefix = "/app0/r2/";
    constexpr const char* r2Prefix = "r2/";
    if (result.compare(0, std::strlen(appPrefix), appPrefix) == 0)
        result.erase(0, std::strlen(appPrefix));
    else if (result.compare(0, std::strlen(r2Prefix), r2Prefix) == 0)
        result.erase(0, std::strlen(r2Prefix));
    while (!result.empty() && result[0] == '/') result.erase(0, 1);
    return result;
}

inline bool RpakStreamPathMatches(const std::string& embedded, const char* requested) {
    return !embedded.empty() && NormaliseRpakStreamPath(embedded.c_str()) ==
        NormaliseRpakStreamPath(requested);
}
}  // namespace northstar::ps4::mods
