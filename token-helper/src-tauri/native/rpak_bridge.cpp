// A C interface to the runtime's offline RPak converter
// (launcher/include/northstar_ps4/rpak_texture_converter.h), so the token
// helper converts a downloaded mod's PC paks for the PS4 with the same code
// as scripts/Convert-NorthstarModRpaks.ps1. Used from src/rpak.rs.
#include "northstar_ps4/rpak_texture_converter.h"

#include <cstddef>
#include <cstdint>
#include <exception>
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

}  // extern "C"
