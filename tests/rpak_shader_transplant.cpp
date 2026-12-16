// Host tests for swapping a PC map pak's shaders for the PS4 game's own
// compiled ones, on small synthetic paks.
#include "northstar_ps4/rpak_shader_transplant.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace northstar::ps4::mods;

namespace {

struct PakAsset {
    std::uint64_t guid;
    const char* type;
    std::uint32_t headPage, headOffset, headSize, cpuPage, cpuOffset;
};

struct PakBuilder {
    std::vector<std::vector<std::uint8_t>> pages;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pointers;
    std::vector<PakAsset> assets;

    std::uint8_t* At(std::uint32_t page, std::uint32_t offset) { return pages[page].data() + offset; }
    void Pointer(std::uint32_t page, std::uint32_t offset, std::uint32_t targetPage, std::uint32_t targetOffset) {
        RpakPutU32(At(page, offset), targetPage);
        RpakPutU32(At(page, offset + 4), targetOffset);
        pointers.emplace_back(page, offset);
    }
    std::vector<std::uint8_t> Build() const {
        std::vector<std::uint8_t> out(0x58, 0);
        std::memcpy(out.data(), "RPak", 4);
        RpakPutU16(out.data() + 4, 7);
        RpakPutU16(out.data() + 0x3a, 1);
        RpakPutU16(out.data() + 0x3c, static_cast<std::uint16_t>(pages.size()));
        RpakPutU32(out.data() + 0x40, static_cast<std::uint32_t>(pointers.size()));
        RpakPutU32(out.data() + 0x44, static_cast<std::uint32_t>(assets.size()));
        std::uint8_t slab[16] = {};
        RpakPutU32(slab + 4, 8);
        std::uint64_t slabSize = 0;
        for (const auto& page : pages) slabSize = (slabSize + 7) / 8 * 8 + page.size();
        RpakPutU64(slab + 8, slabSize);
        out.insert(out.end(), slab, slab + 16);
        for (const auto& page : pages) {
            std::uint8_t entry[12] = {};
            RpakPutU32(entry + 4, 8);
            RpakPutU32(entry + 8, static_cast<std::uint32_t>(page.size()));
            out.insert(out.end(), entry, entry + 12);
        }
        for (const auto& pointer : pointers) {
            std::uint8_t entry[8];
            RpakPutU32(entry, pointer.first);
            RpakPutU32(entry + 4, pointer.second);
            out.insert(out.end(), entry, entry + 8);
        }
        for (const auto& asset : assets) {
            std::uint8_t entry[72] = {};
            RpakPutU64(entry, asset.guid);
            RpakPutU32(entry + 16, asset.headPage);
            RpakPutU32(entry + 20, asset.headOffset);
            RpakPutU32(entry + 24, asset.cpuPage);
            RpakPutU32(entry + 28, asset.cpuOffset);
            RpakPutU16(entry + 40, static_cast<std::uint16_t>(pages.size()));
            RpakPutU32(entry + 60, asset.headSize);
            std::memcpy(entry + 68, asset.type, 4);
            out.insert(out.end(), entry, entry + 72);
        }
        for (const auto& page : pages) out.insert(out.end(), page.begin(), page.end());
        RpakPutU64(out.data() + 0x18, out.size());
        RpakPutU64(out.data() + 0x28, out.size());
        return out;
    }
};

constexpr std::uint64_t kPs4Set = 0x2000, kPs4Vertex = 0x1001, kPs4Pixel = 0x1002;
constexpr std::uint64_t kPcSet = 0x8000, kPcVertex = 0x9001, kPcPixel = 0x9002;

// A PS4 common.rpak: one shader set and its two shaders. The vertex
// shader's CPU data points on at a third page, which must come along.
std::vector<std::uint8_t> Ps4Pak() {
    PakBuilder pak;
    pak.pages = {std::vector<std::uint8_t>(176, 0), std::vector<std::uint8_t>(16, 0),
        std::vector<std::uint8_t>(16, 0), std::vector<std::uint8_t>(16, 0)};
    std::memset(pak.At(0, kShaderSetPropsBegin), 0xaa, kShaderSetPropsSize);
    RpakPutU64(pak.At(0, kShaderSetVertexShader), kPs4Vertex);
    RpakPutU64(pak.At(0, kShaderSetPixelShader), kPs4Pixel);
    std::memcpy(pak.At(0, 88), "uberSamp2222_fix", 17);
    pak.Pointer(0, 8, 0, 88);
    pak.Pointer(0, 112 + 0x10, 1, 0);
    pak.Pointer(0, 112 + 0x18, 1, 8);
    pak.Pointer(0, 144 + 0x10, 2, 0);
    pak.Pointer(0, 144 + 0x18, 2, 8);
    pak.Pointer(1, 0, 3, 0);
    std::memcpy(pak.At(1, 8), "VSps4dat", 8);
    std::memcpy(pak.At(2, 0), "PSps4dat", 8);
    std::memcpy(pak.At(3, 0), "Shdrblob", 8);
    pak.assets = {{kPs4Set, "shds", 0, 0, 88, 0, 0}, {kPs4Vertex, "shdr", 0, 112, 32, 1, 0},
        {kPs4Pixel, "shdr", 0, 144, 32, 2, 0}};
    return pak.Build();
}

// A PC map pak: a material's set and its two DXBC shaders.
std::vector<std::uint8_t> PcPak(const char* setName) {
    PakBuilder pak;
    pak.pages = {std::vector<std::uint8_t>(240, 0), std::vector<std::uint8_t>(64, 0)};
    RpakPutU64(pak.At(0, kShaderSetVertexShader), kPcVertex);
    RpakPutU64(pak.At(0, kShaderSetPixelShader), kPcPixel);
    std::memset(pak.At(0, kShaderSetPropsBegin), 0xaa, kShaderSetPropsSize);
    std::memcpy(pak.At(0, 176), setName, std::strlen(setName) + 1);
    std::memcpy(pak.At(0, 208), "pcshader", 9);
    pak.Pointer(0, 8, 0, 176);
    for (std::uint32_t head : {88u, 120u}) {
        pak.Pointer(0, head, 0, 208);
        pak.Pointer(0, head + 0x10, 1, 0);
        pak.Pointer(0, head + 0x18, 1, 32);
    }
    std::memcpy(pak.At(1, 0), "DXBC", 4);
    pak.assets = {{kPcSet, "shds", 0, 0, 88, 0, 0}, {kPcVertex, "shdr", 0, 88, 32, 1, 32},
        {kPcPixel, "shdr", 0, 120, 32, 1, 48}};
    return pak.Build();
}

bool Transplant(std::vector<std::uint8_t>& pc, const std::vector<std::uint8_t>& ps4, ShaderTransplantPlan& plan,
    std::string& error) {
    RpakView ps4View;
    assert(ParseRpakView(ps4.data(), ps4.size(), ps4View, error));
    Ps4ShaderIndex index;
    IndexPs4ShaderPak("common.rpak", ps4View, index);
    // The index survives being saved and loaded.
    Ps4ShaderIndex loaded;
    assert(LoadPs4ShaderIndex(SavePs4ShaderIndex(index), loaded));
    assert(SavePs4ShaderIndex(loaded) == SavePs4ShaderIndex(index));
    RpakView pcView;
    if (!ParseRpakView(pc.data(), pc.size(), pcView, error)) return false;
    if (!PlanShaderTransplant(pcView, loaded, plan, error)) return false;
    const PakLoader load = [&](const std::string& name, std::vector<std::uint8_t>& bytes, std::string& reason) {
        if (name != "common.rpak") { reason = "missing"; return false; }
        bytes = ps4;
        return true;
    };
    return ApplyShaderTransplant(pc, plan, load, error);
}

void TestNamedSet() {
    const auto ps4 = Ps4Pak();
    auto pc = PcPak("world/rock/uberSamp2222_fix");
    const std::size_t before = pc.size();
    ShaderTransplantPlan plan;
    std::string error;
    assert(Transplant(pc, ps4, plan, error));
    assert(plan.guessed == 0 && plan.shaders.size() == 2 && plan.sets.size() == 1);
    assert(plan.sets[0].variant == "uberSamp2222_fix");
    assert(ShaderTransplantPaks(plan) == std::vector<std::string>{"common.rpak"});
    assert(pc.size() > before);

    RpakView view;
    assert(ParseRpakView(pc.data(), pc.size(), view, error) && view.end == pc.size());
    // PS4 pages 1, 2 and 3 were copied in after the PC pak's two pages.
    assert(view.pages.size() == 5);
    assert(view.pointers.size() == 7 + 1);
    for (const auto& asset : view.assets) assert(RpakReadU16(pc.data() + asset.entry + 40) == 5);
    const auto& vertex = view.assets[1];
    const auto& pixel = view.assets[2];
    assert(vertex.cpuPage >= 2 && pixel.cpuPage >= 2 && vertex.cpuPage != pixel.cpuPage);
    // The PC name pointer stays; the data pointers reach the PS4 bytes.
    const std::uint8_t* head = view.At(vertex.headPage, vertex.headOffset);
    assert(view.String(RpakReadU32(head), RpakReadU32(head + 4)) == "pcshader");
    assert(std::memcmp(view.At(RpakReadU32(head + 0x18), RpakReadU32(head + 0x1c)), "VSps4dat", 8) == 0);
    const std::uint8_t* cpu = view.At(vertex.cpuPage, vertex.cpuOffset);
    assert(std::memcmp(view.At(RpakReadU32(cpu), RpakReadU32(cpu + 4)), "Shdrblob", 8) == 0);
    assert(std::memcmp(view.At(pixel.cpuPage, pixel.cpuOffset), "PSps4dat", 8) == 0);
    std::uint8_t props[kShaderSetPropsSize];
    std::memset(props, 0xaa, sizeof props);
    assert(std::memcmp(view.At(0, kShaderSetPropsBegin), props, sizeof props) == 0);
}

void TestGuessedSet() {
    // A set named by a hash is matched by its properties instead.
    auto pc = PcPak("world/rock/3f1c2a");
    ShaderTransplantPlan plan;
    std::string error;
    assert(Transplant(pc, Ps4Pak(), plan, error));
    assert(plan.guessed == 1 && plan.sets[0].variant == "uberSamp2222_fix");
}

void TestRefusals() {
    std::string error;
    ShaderTransplantPlan plan;
    // No PS4 set has these properties.
    auto pc = PcPak("world/rock/3f1c2a");
    RpakView view;
    assert(ParseRpakView(pc.data(), pc.size(), view, error));
    Ps4ShaderIndex empty;
    assert(!PlanShaderTransplant(view, empty, plan, error));
    assert(error.find("no PS4 shader matches") != std::string::npos);
    // Compressed paks are refused before anything else.
    pc[7] = 1;  // flag 0x100
    assert(!ParseRpakView(pc.data(), pc.size(), view, error) && error == "the RPak is compressed");
    // A bad index doesn't load.
    Ps4ShaderIndex index;
    assert(!LoadPs4ShaderIndex("S 1 2 3\n", index));
    assert(!LoadPs4ShaderIndex("", index));
    // Base and common paks are read before patches.
    assert(RpakPreferPak("common.rpak", "mp_eden.rpak"));
    assert(RpakPreferPak("mp_eden.rpak", "common(01).rpak"));
    assert(RpakPreferPak("mp_eden.rpak", "mp_grave.rpak") == (std::string("mp_eden.rpak") < "mp_grave.rpak"));
}

}  // namespace

int main() {
    TestNamedSet();
    TestGuessedSet();
    TestRefusals();
    std::puts("rpak_shader_transplant: ok");
    return 0;
}
