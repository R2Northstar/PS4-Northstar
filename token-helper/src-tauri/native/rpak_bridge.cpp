// A C interface to the runtime's offline RPak converter
// (launcher/include/northstar_ps4/rpak_texture_converter.h), so the token
// helper converts a downloaded mod's PC paks for the PS4 with the same code
// as scripts/Convert-NorthstarModRpaks.ps1. Used from src/rpak.rs.
#include "northstar_ps4/rpak_shader_transplant.h"
#include "northstar_ps4/rpak_texture_converter.h"
#include "rtech_decompress.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <vector>

using namespace northstar::ps4::mods;

namespace {
struct Converted {
    std::vector<std::uint8_t> rpak;
    std::vector<std::vector<std::uint8_t>> starpaks;
};

void CopyMessage(const std::string& text, char* out, std::size_t capacity) {
    if (!out || capacity == 0) return;
    const std::size_t n = text.size() < capacity - 1 ? text.size() : capacity - 1;
    for (std::size_t i = 0; i < n; ++i) out[i] = text[i];
    out[n] = '\0';
}
}  // namespace

extern "C" {

// The STARPak paths the RPak names, each followed by '\n'. Returns the length
// of the whole list (written only when it fits in `capacity`), or -1 when the
// RPak can't be parsed.
long long ns_rpak_starpak_refs(const std::uint8_t* rpak, std::size_t size, char* out, std::size_t capacity) {
    try {
        std::vector<std::string> references;
        if (!ParseRpakStarpakReferences(rpak, size, references)) return -1;
        std::string joined;
        for (const std::string& reference : references) joined += reference + "\n";
        if (out && joined.size() <= capacity) {
            for (std::size_t i = 0; i < joined.size(); ++i) out[i] = joined[i];
        }
        return static_cast<long long>(joined.size());
    } catch (...) {
        return -1;
    }
}

// Converts an RPak and the STARPaks it names (in the order of
// ns_rpak_starpak_refs; a size of 0 for one that isn't there). Returns a
// handle to the results, or null with the reason in `error`.
void* ns_rpak_convert(const std::uint8_t* rpak, std::size_t size, const std::uint8_t* const* starpaks,
    const std::size_t* sizes, std::size_t count, char* error, std::size_t errorCapacity) {
    try {
        Converted* result = new Converted();
        result->rpak.assign(rpak, rpak + size);
        result->starpaks.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            if (sizes[i] != 0) result->starpaks[i].assign(starpaks[i], starpaks[i] + sizes[i]);
        }
        RpakPs4ConversionReport report;
        std::string reason;
        if (!ConvertRpakTexturesToPs4(result->rpak, result->starpaks, report, reason)) {
            CopyMessage(reason.empty() ? "the converter refused it" : reason, error, errorCapacity);
            delete result;
            return nullptr;
        }
        return result;
    } catch (const std::bad_alloc&) {
        CopyMessage("out of memory", error, errorCapacity);
    } catch (const std::exception& e) {
        CopyMessage(e.what(), error, errorCapacity);
    } catch (...) {
        CopyMessage("the converter failed", error, errorCapacity);
    }
    return nullptr;
}

// One result: index -1 is the RPak, 0.. the STARPaks. Sets `data` and returns
// the size (0 for a STARPak that wasn't given).
std::size_t ns_rpak_output(void* handle, long long index, const std::uint8_t** data) {
    const Converted* result = static_cast<const Converted*>(handle);
    const std::vector<std::uint8_t>* bytes = nullptr;
    if (index < 0) {
        bytes = &result->rpak;
    } else if (static_cast<std::size_t>(index) < result->starpaks.size()) {
        bytes = &result->starpaks[static_cast<std::size_t>(index)];
    }
    *data = bytes && !bytes->empty() ? bytes->data() : nullptr;
    return bytes ? bytes->size() : 0;
}

void ns_rpak_free(void* handle) {
    delete static_cast<Converted*>(handle);
}

// How many of an RPak's shaders hold PC (DXBC) bytecode, or -1 when the RPak
// can't be read.
long long ns_rpak_pc_shaders(const std::uint8_t* rpak, std::size_t size) {
    RpakTexturePlatforms platforms;
    if (!InspectRpakTexturePlatforms(rpak, size, platforms)) return -1;
    return static_cast<long long>(platforms.shaders);
}

// An index of the PS4 game's shader sets, built one pak at a time
// (rpak_shader_transplant.h).
void* ns_ps4_index_new() {
    try {
        return new Ps4ShaderIndex();
    } catch (...) {
        return nullptr;
    }
}

// Adds one of the PS4 game's paks (compressed, as the game has it). False
// when it can't be decompressed or read.
bool ns_ps4_index_add(void* index, const char* name, const std::uint8_t* pak, std::size_t size) {
    try {
        std::vector<std::uint8_t> bytes;
        RpakView view;
        std::string error;
        if (!RtechDecompressPak(pak, size, bytes) || !ParseRpakView(bytes.data(), bytes.size(), view, error)) return false;
        IndexPs4ShaderPak(name, view, *static_cast<Ps4ShaderIndex*>(index));
        return true;
    } catch (...) {
        return false;
    }
}

// The index as text (SavePs4ShaderIndex), copied like ns_rpak_starpak_refs.
long long ns_ps4_index_text(void* index, char* out, std::size_t capacity) {
    try {
        const std::string text = SavePs4ShaderIndex(*static_cast<Ps4ShaderIndex*>(index));
        if (out && text.size() <= capacity) {
            for (std::size_t i = 0; i < text.size(); ++i) out[i] = text[i];
        }
        return static_cast<long long>(text.size());
    } catch (...) {
        return -1;
    }
}

void ns_ps4_index_free(void* index) {
    delete static_cast<Ps4ShaderIndex*>(index);
}

// Gives an RPak's PC shaders the PS4 game's own (rpak_shader_transplant.h),
// reading the paks it needs from `paksDir` (UTF-8: the game's r2/paks/PS4).
// Returns a handle for ns_rpak_output(handle, -1, ...), or null with the
// reason in `error`.
void* ns_rpak_transplant_shaders(const std::uint8_t* rpak, std::size_t size, const char* indexText,
    std::size_t indexSize, const char* paksDir, char* error, std::size_t errorCapacity) {
    try {
        Ps4ShaderIndex index;
        if (!LoadPs4ShaderIndex(std::string(indexText, indexSize), index)) {
            CopyMessage("the PS4 shader index can't be read", error, errorCapacity);
            return nullptr;
        }
        Converted* result = new Converted();
        result->rpak.assign(rpak, rpak + size);
        RpakView view;
        ShaderTransplantPlan plan;
        std::string reason;
        if (!ParseRpakView(result->rpak.data(), result->rpak.size(), view, reason) ||
            !PlanShaderTransplant(view, index, plan, reason)) {
            CopyMessage(reason, error, errorCapacity);
            delete result;
            return nullptr;
        }
        const std::filesystem::path dir = std::filesystem::u8path(paksDir);
        PakLoader load = [&](const std::string& name, std::vector<std::uint8_t>& bytes, std::string& why) {
            if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos || name.find("..") != std::string::npos) {
                why = "bad pak name";
                return false;
            }
            std::ifstream file(dir / std::filesystem::u8path(name), std::ios::binary);
            if (!file) {
                why = "not found";
                return false;
            }
            const std::vector<std::uint8_t> raw{std::istreambuf_iterator<char>(file), {}};
            if (!RtechDecompressPak(raw.data(), raw.size(), bytes)) {
                why = "it can't be decompressed";
                return false;
            }
            return true;
        };
        if (!ApplyShaderTransplant(result->rpak, plan, load, reason)) {
            CopyMessage(reason, error, errorCapacity);
            delete result;
            return nullptr;
        }
        return result;
    } catch (const std::bad_alloc&) {
        CopyMessage("out of memory", error, errorCapacity);
    } catch (const std::exception& e) {
        CopyMessage(e.what(), error, errorCapacity);
    } catch (...) {
        CopyMessage("the shader conversion failed", error, errorCapacity);
    }
    return nullptr;
}

}  // extern "C"
