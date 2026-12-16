#pragma once
#include "mod_rpaks.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <tuple>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

// Gives a PC RPak's shaders the PS4 game's own compiled shaders.
//
// TF1 map ports ship their shaders in their patch pak as DXBC, which the PS4
// cannot run, and nothing outside Sony's SDK compiles PS4 shaders. Each shader
// set ('shds') is named "<material>/<variant>", where the variant is one of
// Respawn's uber-shader permutations ("uberSamp2222_fix"), and the PS4 game
// has exactly one set of each variant, with the same name and GUID as on PC.
// So every shader ('shdr') the pak owns keeps its GUID, but its header and
// CPU data are replaced by the PS4 game's shader for the same variant: the
// pages holding that shader are copied whole from the PS4 pak, after the
// pak's own pages, with their pointers. Nothing else in the pak changes, so
// its materials, dependencies and GUIDs stay as they were.
//
// A set whose name is hashed ("terminal_<hash>") is matched by its texture
// and sampler counts (the 0x10-0x48 block, identical between PC and PS4 for
// every named set), its vertex shader (a PS4 set's, or the suffix of a named
// set sharing it) and whether its pixel shader discards (an alpha-tested
// "Cut" variant).
//
// The PS4 paks are read through `PakLoader`, which returns them decompressed;
// the RTech decompressor isn't part of this header.
namespace northstar::ps4::mods {

constexpr std::uint32_t RpakFourCc(const char (&text)[5]) {
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(text[0])) |
        (static_cast<std::uint32_t>(static_cast<std::uint8_t>(text[1])) << 8) |
        (static_cast<std::uint32_t>(static_cast<std::uint8_t>(text[2])) << 16) |
        (static_cast<std::uint32_t>(static_cast<std::uint8_t>(text[3])) << 24);
}

inline std::uint64_t RpakU64(const std::uint8_t* data) {
    std::uint64_t value = 0;
    for (int i = 7; i >= 0; --i) value = (value << 8) | data[i];
    return value;
}

inline void RpakPutU16(std::uint8_t* data, std::uint16_t value) {
    data[0] = static_cast<std::uint8_t>(value);
    data[1] = static_cast<std::uint8_t>(value >> 8);
}

inline void RpakPutU32(std::uint8_t* data, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) data[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

inline void RpakPutU64(std::uint8_t* data, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) data[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

// The tables and pages of an uncompressed v7 RPak. A patch pak (one of the
// game's "name(NN).rpak") holds only the pages from `firstPage` on; the rest
// come from the paks it patches and are absent here.
struct RpakView {
    struct Slab { std::uint32_t flags = 0, align = 0; std::uint64_t size = 0; };
    struct Page { std::uint32_t slab = 0, align = 0, size = 0; std::size_t offset = 0; bool present = false; };
    struct Asset {
        std::uint64_t guid = 0;
        std::uint32_t headPage = 0, headOffset = 0, cpuPage = 0, cpuOffset = 0, headSize = 0, type = 0;
        std::size_t entry = 0;  // file offset of the 72-byte asset entry
    };
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    std::size_t slabsOffset = 0, pagesOffset = 0, pointersOffset = 0, assetsOffset = 0, end = 0;
    std::size_t firstPage = 0;
    std::vector<Slab> slabs;
    std::vector<Page> pages;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pointers;  // (page, offset)
    std::vector<Asset> assets;

    bool Has(std::uint32_t page, std::uint32_t offset, std::size_t length) const {
        return page < pages.size() && pages[page].present && offset <= pages[page].size &&
            length <= pages[page].size - offset;
    }
    const std::uint8_t* At(std::uint32_t page, std::uint32_t offset) const {
        return data + pages[page].offset + offset;
    }
    // A NUL-terminated string at a page pointer, or "" when it isn't there.
    std::string String(std::uint32_t page, std::uint32_t offset) const {
        if (!Has(page, offset, 1)) return {};
        const std::uint8_t* begin = At(page, offset);
        const std::uint8_t* limit = data + pages[page].offset + pages[page].size;
        const std::uint8_t* end = std::find(begin, limit, 0);
        return end == limit ? std::string() : std::string(begin, end);
    }
};

inline bool ParseRpakView(const std::uint8_t* data, std::size_t size, RpakView& view, std::string& error) {
    view = RpakView();
    view.data = data;
    view.size = size;
    if (!data || size < 0x58 || std::memcmp(data, "RPak", 4) != 0 || RpakReadU16(data + 4) != 7) {
        error = "not a Titanfall 2 v7 RPak";
        return false;
    }
    if (RpakReadU16(data + 6) & 0x100) {
        error = "the RPak is compressed";
        return false;
    }
    const std::size_t pathSize = RpakReadU16(data + 0x38);
    const std::size_t slabCount = RpakReadU16(data + 0x3a);
    const std::size_t pageCount = RpakReadU16(data + 0x3c);
    const std::size_t patchIndex = RpakReadU16(data + 0x3e);
    const std::size_t pointerCount = RpakReadU32(data + 0x40);
    const std::size_t assetCount = RpakReadU32(data + 0x44);
    const std::size_t usesCount = RpakReadU32(data + 0x48);
    const std::size_t dependentsCount = RpakReadU32(data + 0x4c);
    const std::size_t unknown7 = RpakReadU32(data + 0x50);
    const std::size_t unknown8 = RpakReadU32(data + 0x54);
    std::size_t cursor = 0x58;
    std::size_t patchDataSize = 0;
    if (patchIndex) {
        if (size - cursor < 8) { error = "bad patch header"; return false; }
        patchDataSize = RpakReadU32(data + cursor);
        view.firstPage = RpakReadU32(data + cursor + 4);
        cursor += 8;
        if (!RpakAdvance(cursor, patchIndex, 16 + 2, size)) { error = "bad patch header"; return false; }
    }
    if (!RpakAdvance(cursor, pathSize, 1, size)) { error = "bad path table"; return false; }
    view.slabsOffset = cursor;
    if (!RpakAdvance(cursor, slabCount, 16, size)) { error = "bad slab table"; return false; }
    view.pagesOffset = cursor;
    if (!RpakAdvance(cursor, pageCount, 12, size)) { error = "bad page table"; return false; }
    view.pointersOffset = cursor;
    if (!RpakAdvance(cursor, pointerCount, 8, size)) { error = "bad pointer table"; return false; }
    view.assetsOffset = cursor;
    if (!RpakAdvance(cursor, assetCount, 72, size) || !RpakAdvance(cursor, usesCount, 8, size) ||
        !RpakAdvance(cursor, dependentsCount, 4, size) || !RpakAdvance(cursor, unknown7, 4, size) ||
        !RpakAdvance(cursor, unknown8, 1, size) || !RpakAdvance(cursor, patchDataSize, 1, size)) {
        error = "bad asset tables";
        return false;
    }
    for (std::size_t i = 0; i < slabCount; ++i) {
        const std::uint8_t* slab = data + view.slabsOffset + i * 16;
        view.slabs.push_back({RpakReadU32(slab), RpakReadU32(slab + 4), RpakU64(slab + 8)});
    }
    if (view.firstPage > pageCount) { error = "bad patch page"; return false; }
    for (std::size_t i = 0; i < pageCount; ++i) {
        const std::uint8_t* page = data + view.pagesOffset + i * 12;
        RpakView::Page p{RpakReadU32(page), RpakReadU32(page + 4), RpakReadU32(page + 8), 0, false};
        if (p.slab >= slabCount) { error = "a page names a missing slab"; return false; }
        if (i >= view.firstPage) {
            p.offset = cursor;
            p.present = true;
            if (!RpakAdvance(cursor, p.size, 1, size)) { error = "page data is truncated"; return false; }
        }
        view.pages.push_back(p);
    }
    view.end = cursor;
    for (std::size_t i = 0; i < pointerCount; ++i) {
        const std::uint8_t* pointer = data + view.pointersOffset + i * 8;
        view.pointers.emplace_back(RpakReadU32(pointer), RpakReadU32(pointer + 4));
    }
    for (std::size_t i = 0; i < assetCount; ++i) {
        const std::size_t entry = view.assetsOffset + i * 72;
        const std::uint8_t* a = data + entry;
        RpakView::Asset asset;
        asset.guid = RpakU64(a);
        asset.headPage = RpakReadU32(a + 16);
        asset.headOffset = RpakReadU32(a + 20);
        asset.cpuPage = RpakReadU32(a + 24);
        asset.cpuOffset = RpakReadU32(a + 28);
        asset.headSize = RpakReadU32(a + 60);
        asset.type = RpakReadU32(a + 68);
        asset.entry = entry;
        view.assets.push_back(asset);
    }
    return true;
}

// ---- The PS4 game's shader sets ------------------------------------------

constexpr std::size_t kShaderSetHeadSize = 88;
constexpr std::size_t kShaderSetPropsBegin = 0x10;
constexpr std::size_t kShaderSetPropsSize = 0x38;  // 0x10-0x48: input, texture and sampler counts
constexpr std::size_t kShaderSetVertexShader = 72;
constexpr std::size_t kShaderSetPixelShader = 80;
constexpr std::size_t kShaderHeadSize = 32;

struct Ps4ShaderSet {
    std::uint64_t guid = 0, vertexShader = 0, pixelShader = 0;
    std::string props;  // kShaderSetPropsSize raw bytes
    std::string name;   // "uberSamp2222_fix"
    std::string pak;    // a pak holding its header
};

// Shaders ('shdr') by GUID, with the paks holding their header and CPU data.
struct Ps4ShaderIndex {
    std::vector<Ps4ShaderSet> sets;
    std::map<std::uint64_t, std::vector<std::string>> shaders;
};

inline std::string RpakHex(const std::string& bytes) {
    static const char* digits = "0123456789abcdef";
    std::string text;
    for (unsigned char c : bytes) {
        text += digits[c >> 4];
        text += digits[c & 15];
    }
    return text;
}

inline bool RpakUnhex(const std::string& text, std::string& bytes) {
    auto value = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    if (text.size() % 2) return false;
    bytes.clear();
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int high = value(text[i]), low = value(text[i + 1]);
        if (high < 0 || low < 0) return false;
        bytes += static_cast<char>(high * 16 + low);
    }
    return true;
}

inline std::string RpakGuidText(std::uint64_t guid) {
    std::string bytes(8, '\0');
    for (int i = 0; i < 8; ++i) bytes[i] = static_cast<char>(guid >> (8 * (7 - i)));
    return RpakHex(bytes);
}

inline bool RpakParseGuid(const std::string& text, std::uint64_t& guid) {
    std::string bytes;
    if (text.size() != 16 || !RpakUnhex(text, bytes)) return false;
    guid = 0;
    for (unsigned char c : bytes) guid = (guid << 8) | c;
    return true;
}

// Adds one decompressed PS4 pak's shader sets and shaders to `index`.
inline void IndexPs4ShaderPak(const std::string& pakName, const RpakView& pak, Ps4ShaderIndex& index) {
    const std::uint32_t kShaderSet = RpakFourCc("shds"), kShader = RpakFourCc("shdr");
    for (const auto& asset : pak.assets) {
        if (asset.type == kShaderSet && asset.headSize >= kShaderSetHeadSize &&
            pak.Has(asset.headPage, asset.headOffset, kShaderSetHeadSize)) {
            const std::uint8_t* head = pak.At(asset.headPage, asset.headOffset);
            Ps4ShaderSet set;
            set.guid = asset.guid;
            set.vertexShader = RpakU64(head + kShaderSetVertexShader);
            set.pixelShader = RpakU64(head + kShaderSetPixelShader);
            set.props.assign(reinterpret_cast<const char*>(head + kShaderSetPropsBegin), kShaderSetPropsSize);
            set.name = pak.String(RpakReadU32(head + 8), RpakReadU32(head + 12));
            set.pak = pakName;
            if (!set.name.empty()) index.sets.push_back(set);
        } else if (asset.type == kShader && asset.headSize >= kShaderHeadSize &&
            pak.Has(asset.headPage, asset.headOffset, kShaderHeadSize) && pak.Has(asset.cpuPage, asset.cpuOffset, 1)) {
            index.shaders[asset.guid].push_back(pakName);
        }
    }
}

// One line per entry: "S <guid> <vs> <ps> <props hex> <pak> <name>" and
// "H <guid> <pak>", for the helper to keep between runs.
inline std::string SavePs4ShaderIndex(const Ps4ShaderIndex& index) {
    std::string text;
    for (const auto& set : index.sets)
        text += "S " + RpakGuidText(set.guid) + " " + RpakGuidText(set.vertexShader) + " " +
            RpakGuidText(set.pixelShader) + " " + RpakHex(set.props) + " " + set.pak + " " + set.name + "\n";
    for (const auto& shader : index.shaders)
        for (const auto& pak : shader.second) text += "H " + RpakGuidText(shader.first) + " " + pak + "\n";
    return text;
}

inline bool LoadPs4ShaderIndex(const std::string& text, Ps4ShaderIndex& index) {
    index = Ps4ShaderIndex();
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::vector<std::string> fields;
        std::size_t field = start;
        for (std::size_t i = start; i <= end; ++i) {
            if (i == end || text[i] == ' ') {
                fields.push_back(text.substr(field, i - field));
                field = i + 1;
            }
        }
        start = end + 1;
        if (fields.size() == 7 && fields[0] == "S") {
            Ps4ShaderSet set;
            if (!RpakParseGuid(fields[1], set.guid) || !RpakParseGuid(fields[2], set.vertexShader) ||
                !RpakParseGuid(fields[3], set.pixelShader) || !RpakUnhex(fields[4], set.props) ||
                set.props.size() != kShaderSetPropsSize)
                return false;
            set.pak = fields[5];
            set.name = fields[6];
            index.sets.push_back(set);
        } else if (fields.size() == 3 && fields[0] == "H") {
            std::uint64_t guid = 0;
            if (!RpakParseGuid(fields[1], guid)) return false;
            index.shaders[guid].push_back(fields[2]);
        } else if (!(fields.size() == 1 && fields[0].empty())) {
            return false;
        }
    }
    return !index.sets.empty();
}

// Paks to read a shader from, best first: base paks before patches, common
// paks (always loaded, and full) first.
inline bool RpakPreferPak(const std::string& a, const std::string& b) {
    auto rank = [](const std::string& name) {
        return std::make_tuple(name.find('(') != std::string::npos, name.rfind("common", 0) != 0, name.size(), name);
    };
    return rank(a) < rank(b);
}

// ---- Planning ---------------------------------------------------------------

// Whether a PC shader's first bytecode blob discards pixels (DXBC opcode 13),
// which marks an alpha-tested ("Cut") shader.
inline bool RpakDxbcShaderDiscards(const RpakView& pak, const RpakView::Asset& shader) {
    if (!pak.Has(shader.cpuPage, shader.cpuOffset, 16)) return false;
    const std::uint8_t* entry = pak.At(shader.cpuPage, shader.cpuOffset);
    const std::uint32_t page = RpakReadU32(entry), offset = RpakReadU32(entry + 4), size = RpakReadU32(entry + 8);
    if (!pak.Has(page, offset, size) || size < 32) return false;
    const std::uint8_t* blob = pak.At(page, offset);
    if (std::memcmp(blob, "DXBC", 4) != 0) return false;
    const std::uint32_t chunks = RpakReadU32(blob + 28);
    for (std::uint32_t i = 0; i < chunks && 32 + 4 * (i + 1) <= size; ++i) {
        const std::uint32_t at = RpakReadU32(blob + 32 + 4 * i);
        if (at > size || size - at < 16) continue;
        if (std::memcmp(blob + at, "SHEX", 4) != 0 && std::memcmp(blob + at, "SHDR", 4) != 0) continue;
        const std::uint32_t length = RpakReadU32(blob + at + 4);
        if (length > size - at - 8) return false;
        std::size_t token = at + 16;  // after the version and length tokens
        const std::size_t limit = at + 8 + length;
        while (token + 4 <= limit) {
            const std::uint32_t word = RpakReadU32(blob + token);
            const std::uint32_t opcode = word & 0x7ff;
            std::size_t words = (word >> 24) & 0x7f;
            if (opcode == 13) return true;
            if (opcode == 0x35 && words == 0) words = token + 8 <= limit ? RpakReadU32(blob + token + 4) : 1;
            token += 4 * std::max<std::size_t>(words, 1);
        }
    }
    return false;
}

struct ShaderTransplantPlan {
    struct Shader {
        std::size_t asset = 0;          // index in the PC pak's assets
        std::uint64_t ps4Shader = 0;    // the PS4 shader to copy in
        std::vector<std::string> paks;  // paks holding it, best first
    };
    struct ShaderSet {
        std::size_t asset = 0;
        std::string variant;  // the PS4 set it now matches
        std::string props;
    };
    std::vector<Shader> shaders;
    std::vector<ShaderSet> sets;
    std::size_t guessed = 0;  // sets matched without a variant in their name
};

inline bool PlanShaderTransplant(const RpakView& pak, const Ps4ShaderIndex& index, ShaderTransplantPlan& plan,
    std::string& error) {
    plan = ShaderTransplantPlan();
    const std::uint32_t kShaderSet = RpakFourCc("shds"), kShader = RpakFourCc("shdr");
    std::map<std::string, const Ps4ShaderSet*> byName;
    std::map<std::string, std::vector<const Ps4ShaderSet*>> byProps;
    std::map<std::uint64_t, std::set<std::string>> byVertexShader;
    for (const auto& set : index.sets) {
        if (!byName.count(set.name)) byName[set.name] = &set;
        byProps[set.props].push_back(&set);
        byVertexShader[set.vertexShader].insert(set.name);
    }
    std::map<std::uint64_t, std::size_t> ownShaders;
    for (std::size_t i = 0; i < pak.assets.size(); ++i)
        if (pak.assets[i].type == kShader) ownShaders[pak.assets[i].guid] = i;

    struct OwnSet {
        std::size_t asset;
        std::string variant;
        std::uint64_t vs, ps;
        std::string props;
    };
    std::vector<OwnSet> sets;
    for (std::size_t i = 0; i < pak.assets.size(); ++i) {
        const auto& asset = pak.assets[i];
        if (asset.type != kShaderSet) continue;
        if (asset.headSize < kShaderSetHeadSize || !pak.Has(asset.headPage, asset.headOffset, kShaderSetHeadSize)) {
            error = "a shader set's header is outside its page";
            return false;
        }
        const std::uint8_t* head = pak.At(asset.headPage, asset.headOffset);
        const std::string name = pak.String(RpakReadU32(head + 8), RpakReadU32(head + 12));
        const std::size_t slash = name.rfind('/');
        sets.push_back({i, slash == std::string::npos ? name : name.substr(slash + 1),
            RpakU64(head + kShaderSetVertexShader), RpakU64(head + kShaderSetPixelShader),
            std::string(reinterpret_cast<const char*>(head + kShaderSetPropsBegin), kShaderSetPropsSize)});
    }

    // Sets named after a variant; their vertex shaders tell the suffix
    // (_fix, _skn, _wld: the vertex layout) of unnamed sets sharing them.
    std::map<std::uint64_t, std::string> suffixOfVertexShader;
    std::map<std::size_t, const Ps4ShaderSet*> chosen;
    for (const auto& set : sets) {
        auto found = byName.find(set.variant);
        if (found == byName.end()) continue;
        chosen[set.asset] = found->second;
        const std::size_t underscore = set.variant.rfind('_');
        if (underscore != std::string::npos) suffixOfVertexShader[set.vs] = set.variant.substr(underscore);
    }
    auto endsWith = [](const std::string& text, const std::string& tail) {
        return text.size() >= tail.size() && !text.compare(text.size() - tail.size(), tail.size(), tail);
    };
    for (const auto& set : sets) {
        if (chosen.count(set.asset)) continue;
        std::vector<const Ps4ShaderSet*> candidates;
        auto props = byProps.find(set.props);
        if (props != byProps.end()) candidates = props->second;
        auto shared = byVertexShader.find(set.vs);
        if (shared != byVertexShader.end()) {
            candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                [&](const Ps4ShaderSet* c) { return !shared->second.count(c->name); }), candidates.end());
        } else if (suffixOfVertexShader.count(set.vs)) {
            const std::string suffix = suffixOfVertexShader[set.vs];
            candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                [&](const Ps4ShaderSet* c) { return !endsWith(c->name, suffix); }), candidates.end());
        }
        const auto own = ownShaders.find(set.ps);
        const bool cut = own != ownShaders.end() && RpakDxbcShaderDiscards(pak, pak.assets[own->second]);
        std::vector<const Ps4ShaderSet*> plain;
        for (const auto* c : candidates) {
            const bool special = c->name.find("Add") != std::string::npos ||
                c->name.find("Trans") != std::string::npos || c->name.find("Emit") != std::string::npos ||
                c->name.find("Depth") != std::string::npos || c->name.find("Unlit") != std::string::npos;
            if ((c->name.find("Cut") != std::string::npos) == cut && !special) plain.push_back(c);
        }
        if (!plain.empty()) candidates = plain;
        if (candidates.empty()) {
            error = "no PS4 shader matches its shader set " + set.variant;
            return false;
        }
        std::sort(candidates.begin(), candidates.end(), [](const Ps4ShaderSet* a, const Ps4ShaderSet* b) {
            return std::make_pair(a->name.size(), a->name) < std::make_pair(b->name.size(), b->name);
        });
        chosen[set.asset] = candidates.front();
        ++plan.guessed;
    }

    // Each shader the pak owns gets the PS4 shader of the set using it.
    std::map<std::size_t, std::uint64_t> wanted;
    for (const auto& set : sets) {
        const Ps4ShaderSet* ps4 = chosen[set.asset];
        plan.sets.push_back({set.asset, ps4->name, ps4->props});
        const std::pair<std::uint64_t, std::uint64_t> roles[] = {{set.vs, ps4->vertexShader}, {set.ps, ps4->pixelShader}};
        for (const auto& role : roles) {
            const auto own = ownShaders.find(role.first);
            if (own == ownShaders.end()) continue;  // a shader of the game's own, already on the PS4
            wanted.emplace(own->second, role.second);  // the first set using it decides
        }
    }
    for (const auto& own : ownShaders) {
        const auto want = wanted.find(own.second);
        if (want == wanted.end()) {
            error = "a shader no shader set uses";
            return false;
        }
        const auto paks = index.shaders.find(want->second);
        if (paks == index.shaders.end() || paks->second.empty()) {
            error = "the PS4 game files have no shader " + RpakGuidText(want->second);
            return false;
        }
        ShaderTransplantPlan::Shader shader{own.second, want->second, paks->second};
        std::sort(shader.paks.begin(), shader.paks.end(), RpakPreferPak);
        plan.shaders.push_back(shader);
    }
    return true;
}

// The PS4 paks the plan reads from: the best pak for each shader.
inline std::vector<std::string> ShaderTransplantPaks(const ShaderTransplantPlan& plan) {
    std::set<std::string> paks;
    for (const auto& shader : plan.shaders) paks.insert(shader.paks.front());
    return {paks.begin(), paks.end()};
}

// ---- Applying ---------------------------------------------------------------

using PakLoader = std::function<bool(const std::string& pak, std::vector<std::uint8_t>& bytes, std::string& error)>;

inline bool ApplyShaderTransplant(std::vector<std::uint8_t>& rpak, const ShaderTransplantPlan& plan,
    const PakLoader& load, std::string& error) {
    RpakView pc;
    if (!ParseRpakView(rpak.data(), rpak.size(), pc, error)) return false;
    if (pc.firstPage != 0 || RpakReadU16(rpak.data() + 0x3e) != 0) { error = "patch RPaks are not supported"; return false; }
    if (pc.end != rpak.size()) { error = "unexpected data after the final page"; return false; }
    std::vector<std::uint8_t> out(rpak.begin(), rpak.end());  // edited in place, then reassembled

    std::map<std::string, std::vector<std::uint8_t>> loaded;
    std::map<std::string, RpakView> views;
    auto view = [&](const std::string& name) -> const RpakView* {
        auto found = views.find(name);
        if (found != views.end()) return &found->second;
        std::vector<std::uint8_t>& bytes = loaded[name];
        std::string reason;
        if (!load(name, bytes, reason)) {
            error = "could not read " + name + " from the PS4 game files (" + reason + ")";
            return nullptr;
        }
        RpakView parsed;
        if (!ParseRpakView(bytes.data(), bytes.size(), parsed, reason)) {
            error = name + " in the PS4 game files: " + reason;
            return nullptr;
        }
        return &(views[name] = parsed);
    };

    std::vector<RpakView::Slab> slabs = pc.slabs;
    struct NewPage { std::uint32_t slab, align; std::vector<std::uint8_t> data; };
    std::vector<NewPage> newPages;
    std::map<std::pair<const RpakView*, std::uint32_t>, std::uint32_t> pageMap;
    std::map<const RpakView*, std::map<std::uint32_t, std::vector<std::uint32_t>>> pointersByPage;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> newPointers;
    const std::uint32_t firstNewPage = static_cast<std::uint32_t>(pc.pages.size());

    auto slabFor = [&](std::uint32_t flags, std::uint32_t align) -> std::uint32_t {
        std::uint32_t best = static_cast<std::uint32_t>(slabs.size());
        for (std::uint32_t i = 0; i < slabs.size(); ++i)
            if (slabs[i].flags == flags && (best == slabs.size() || slabs[i].align > slabs[best].align)) best = i;
        if (best == slabs.size()) slabs.push_back({flags, align, 0});
        slabs[best].align = std::max(slabs[best].align, align);
        return best;
    };
    // Copies a PS4 page, and every page its pointers reach, after the pak's own.
    std::function<bool(const RpakView&, std::uint32_t, std::uint32_t&)> copyPage =
        [&](const RpakView& source, std::uint32_t page, std::uint32_t& index) -> bool {
        const auto key = std::make_pair(&source, page);
        const auto found = pageMap.find(key);
        if (found != pageMap.end()) { index = found->second; return true; }
        if (page >= source.pages.size() || !source.pages[page].present) {
            error = "a PS4 shader reaches a page its pak doesn't hold";
            return false;
        }
        if (firstNewPage + newPages.size() >= 0xffff) { error = "too many pages"; return false; }
        const auto& p = source.pages[page];
        index = firstNewPage + static_cast<std::uint32_t>(newPages.size());
        pageMap[key] = index;
        newPages.push_back({slabFor(source.slabs[p.slab].flags, p.align), p.align,
            std::vector<std::uint8_t>(source.data + p.offset, source.data + p.offset + p.size)});
        auto& byPage = pointersByPage[&source];
        if (byPage.empty())
            for (const auto& pointer : source.pointers) byPage[pointer.first].push_back(pointer.second);
        const std::size_t mine = index - firstNewPage;
        for (std::uint32_t at : byPage[page]) {
            if (at > p.size || p.size - at < 8) { error = "a PS4 pointer is outside its page"; return false; }
            const std::uint32_t targetPage = RpakReadU32(newPages[mine].data.data() + at);
            std::uint32_t target = 0;
            if (!copyPage(source, targetPage, target)) return false;
            RpakPutU32(newPages[mine].data.data() + at, target);
            newPointers.emplace_back(index, at);
        }
        return true;
    };

    std::set<std::pair<std::uint32_t, std::uint32_t>> pcPointers(pc.pointers.begin(), pc.pointers.end());
    std::map<std::size_t, std::pair<std::uint32_t, std::uint32_t>> newCpu;  // asset -> cpu pointer
    const std::uint32_t kShader = RpakFourCc("shdr");
    for (const auto& shader : plan.shaders) {
        const RpakView::Asset& own = pc.assets[shader.asset];
        if (own.type != kShader || own.headSize < kShaderHeadSize ||
            !pc.Has(own.headPage, own.headOffset, kShaderHeadSize)) {
            error = "a shader's header is outside its page";
            return false;
        }
        const RpakView* source = nullptr;
        const RpakView::Asset* ps4 = nullptr;
        for (const auto& name : shader.paks) {
            source = view(name);
            if (!source) return false;
            for (const auto& asset : source->assets)
                if (asset.guid == shader.ps4Shader && asset.type == kShader &&
                    source->Has(asset.headPage, asset.headOffset, kShaderHeadSize) &&
                    source->Has(asset.cpuPage, asset.cpuOffset, 1)) {
                    ps4 = &asset;
                    break;
                }
            if (ps4) break;
        }
        if (!ps4) { error = "the PS4 game files have no shader " + RpakGuidText(shader.ps4Shader); return false; }
        // The PS4 header, keeping the PC name pointer; both data pointers
        // must already be pointers in the PC pak, or they wouldn't be fixed up.
        std::uint8_t head[kShaderHeadSize];
        std::memcpy(head, source->At(ps4->headPage, ps4->headOffset), kShaderHeadSize);
        std::memcpy(head, pc.At(own.headPage, own.headOffset), 8);
        std::set<std::pair<std::uint32_t, std::uint32_t>> ps4Pointers(source->pointers.begin(), source->pointers.end());
        for (std::uint32_t field : {0x10u, 0x18u}) {
            if (!ps4Pointers.count({ps4->headPage, ps4->headOffset + field}) ||
                !pcPointers.count({own.headPage, own.headOffset + field})) {
                error = "unexpected shader header layout";
                return false;
            }
            std::uint32_t page = 0;
            if (!copyPage(*source, RpakReadU32(head + field), page)) return false;
            RpakPutU32(head + field, page);
        }
        std::memcpy(out.data() + pc.pages[own.headPage].offset + own.headOffset, head, kShaderHeadSize);
        std::uint32_t cpuPage = 0;
        if (!copyPage(*source, ps4->cpuPage, cpuPage)) return false;
        newCpu[shader.asset] = {cpuPage, ps4->cpuOffset};
    }
    for (const auto& set : plan.sets) {
        const RpakView::Asset& own = pc.assets[set.asset];
        std::memcpy(out.data() + pc.pages[own.headPage].offset + own.headOffset + kShaderSetPropsBegin,
            set.props.data(), kShaderSetPropsSize);
    }
    for (const auto& page : newPages) {
        auto& slab = slabs[page.slab];
        const std::uint64_t align = std::max<std::uint32_t>(page.align, 1);
        slab.size = (slab.size + align - 1) / align * align + page.data.size();
    }
    std::sort(newPointers.begin(), newPointers.end());

    // Header and tables, then the pak's pages, then the copied ones.
    std::vector<std::uint8_t> result(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(pc.slabsOffset));
    for (const auto& slab : slabs) {
        std::uint8_t bytes[16];
        RpakPutU32(bytes, slab.flags);
        RpakPutU32(bytes + 4, slab.align);
        RpakPutU64(bytes + 8, slab.size);
        result.insert(result.end(), bytes, bytes + 16);
    }
    result.insert(result.end(), out.begin() + static_cast<std::ptrdiff_t>(pc.pagesOffset),
        out.begin() + static_cast<std::ptrdiff_t>(pc.pointersOffset));
    for (const auto& page : newPages) {
        std::uint8_t bytes[12];
        RpakPutU32(bytes, page.slab);
        RpakPutU32(bytes + 4, page.align);
        RpakPutU32(bytes + 8, static_cast<std::uint32_t>(page.data.size()));
        result.insert(result.end(), bytes, bytes + 12);
    }
    result.insert(result.end(), out.begin() + static_cast<std::ptrdiff_t>(pc.pointersOffset),
        out.begin() + static_cast<std::ptrdiff_t>(pc.assetsOffset));
    for (const auto& pointer : newPointers) {
        std::uint8_t bytes[8];
        RpakPutU32(bytes, pointer.first);
        RpakPutU32(bytes + 4, pointer.second);
        result.insert(result.end(), bytes, bytes + 8);
    }
    const std::size_t assetsOffset = result.size();
    result.insert(result.end(), out.begin() + static_cast<std::ptrdiff_t>(pc.assetsOffset), out.end());
    for (const auto& page : newPages) result.insert(result.end(), page.data.begin(), page.data.end());

    const std::uint32_t pageCount = firstNewPage + static_cast<std::uint32_t>(newPages.size());
    const std::uint32_t kShaderSet = RpakFourCc("shds"), kMaterial = RpakFourCc("matl");
    for (std::size_t i = 0; i < pc.assets.size(); ++i) {
        std::uint8_t* entry = result.data() + assetsOffset + (pc.assets[i].entry - pc.assetsOffset);
        const auto cpu = newCpu.find(i);
        if (cpu != newCpu.end()) {
            RpakPutU32(entry + 24, cpu->second.first);
            RpakPutU32(entry + 28, cpu->second.second);
        }
        // An asset is set up once the pages up to its pageEnd are in; the
        // shaders, their sets and the materials using them now reach the end.
        const std::uint32_t type = pc.assets[i].type;
        if (type == kShader || type == kShaderSet || type == kMaterial) RpakPutU16(entry + 40, static_cast<std::uint16_t>(pageCount));
    }
    RpakPutU16(result.data() + 0x3a, static_cast<std::uint16_t>(slabs.size()));
    RpakPutU16(result.data() + 0x3c, static_cast<std::uint16_t>(pageCount));
    RpakPutU32(result.data() + 0x40, static_cast<std::uint32_t>(pc.pointers.size() + newPointers.size()));
    RpakPutU64(result.data() + 0x18, result.size());
    RpakPutU64(result.data() + 0x28, result.size());
    RpakView check;
    if (!ParseRpakView(result.data(), result.size(), check, error) || check.end != result.size()) {
        if (error.empty()) error = "the result doesn't parse";
        return false;
    }
    rpak.swap(result);
    return true;
}

}  // namespace northstar::ps4::mods
