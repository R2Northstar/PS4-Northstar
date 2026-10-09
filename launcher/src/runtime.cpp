#include "northstar_ps4/runtime.h"
#include "northstar_ps4/mod_catalog.h"
#include "northstar_ps4/mod_settings.h"
#include "northstar_ps4/mod_callbacks.h"
#include "northstar_ps4/mod_savefiles.h"
#include "northstar_ps4/json_text.h"
#include "northstar_ps4/keyvalues.h"
#include "northstar_ps4/chat_text.h"
#include "northstar_ps4/http_request.h"
#include "northstar_ps4/atlas_server.h"
#include "northstar_ps4/startup_args.h"
#include "northstar_ps4/host_options.h"
#include "northstar_ps4/mod_dependencies.h"
#include "northstar_ps4/audio_override.h"
#include "northstar_ps4/mod_concommands.h"
#include "northstar_ps4/banlist.h"
#include "northstar_ps4/lzss.h"
#include <ctime>
#include "northstar_ps4/particle_manifest.h"
#include "northstar_ps4/datatable_csv.h"
#include "northstar_ps4/localisation_language.h"
#include "northstar_ps4/pdef_diff.h"
#include "northstar_ps4/sq_value.h"
#include "northstar_ps4/pdata_convert.h"
#include "northstar_ps4/persistence_owner.h"
#include "northstar_ps4/persistence_write_state.h"
#include "northstar_ps4/server_list.h"
#include "northstar_ps4/atlas_refresh.h"
#include "northstar_ps4/main_menu_promos.h"
#include "northstar_ps4/mod_archive.h"
#include "northstar_ps4/mod_download.h"

#include <orbis/libkernel.h>
#include <orbis/Net.h>
#include <orbis/NetCtl.h>
#include <orbis/Ssl.h>
#include <orbis/Http.h>
#include <orbis/SystemService.h>
#include <cstring>
#include <cctype>
#include <cstdarg>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <string>
#include <algorithm>
#include <atomic>
#include <memory>
#include "northstar_ps4/mod_vpks.h"
#include "northstar_ps4/mod_rpaks.h"
#include <vector>

// musl's internal libc state (src/internal/libc.h in the musl the OpenOrbis
// toolchain ships): its malloc locks only while threads_minus_1 is non-zero.
// Hidden in libc.a, so it resolves within this module's static link. The
// field offsets match the `cmp [__libc+0xc], 0` in this build's malloc.
struct MuslLibcState {
    int canDoThreads;
    int threaded;
    int secure;
    volatile int threadsMinus1;
};
extern "C" __attribute__((visibility("hidden"))) MuslLibcState __libc;
static MuslLibcState& g_muslLibc = __libc;

// This module's heap memory, from one arena mapped at load.
//
// musl's malloc gets memory with anonymous mmap(0, ...): __expand_heap grows
// the heap that way, and allocations above its mmap threshold are mapped and
// unmapped one by one. The game's own allocator frees a range and maps it
// again at the same address (sceKernelMunmap, then
// sceKernelMapNamedDirectMemory with in_addr), and under shadPS4 an mmap from
// another thread in between can be handed that range: one boot logged this
// module's mmap returning 0x23af7c000, a game thread failing "Unable to map
// 0xc000 bytes at address 0x23af7c000", and a crash. So the
// module maps its arena once, while the game is still starting, and musl's
// internal __mmap/__munmap (which resolve to these definitions instead of
// libc.a's) serve anonymous requests from it in 16 KiB pages. Anything else,
// or a full arena, goes to the real mmap. Pages are zeroed when handed out,
// as anonymous mmap memory is (musl's calloc relies on it).
namespace heaparena {
constexpr std::size_t kPage = 0x4000;
// On a PS4 the arena comes out of the game's flexible memory budget, which
// has about 45 MiB left once client.prx is loaded: a 64 MiB arena left too
// little for server.prx, and the game unloaded client.prx and stopped on a
// black screen. 16 MiB peaked at 4.3 MiB in the menus; the rest
// is left to the game, which needs it to load maps. The runtime's use is
// logged as it grows, and a full arena falls back to mmap.
constexpr std::size_t kArenaSize = 8u * 1024 * 1024;
constexpr std::size_t kPages = kArenaSize / kPage;
unsigned char* g_base = nullptr;
bool g_used[kPages];
std::size_t g_hint = 0;
std::size_t g_usedPages = 0;
std::size_t g_peakPages = 0;
std::atomic_flag g_busy = ATOMIC_FLAG_INIT;
bool g_fullLogged = false;

struct Lock {
    Lock() noexcept { while (g_busy.test_and_set(std::memory_order_acquire)) {} }
    ~Lock() { g_busy.clear(std::memory_order_release); }
};

bool Contains(const void* address) noexcept {
    const auto p = static_cast<const unsigned char*>(address);
    return g_base && p >= g_base && p < g_base + kArenaSize;
}

void* Allocate(std::size_t length) noexcept {
    const std::size_t pages = (length + kPage - 1) / kPage;
    if (!g_base || !pages || pages > kPages) return nullptr;
    std::size_t found = kPages;
    {
        Lock lock;
        // First fit, starting where the last search ended.
        for (std::size_t pass = 0; pass < 2 && found == kPages; ++pass) {
            const std::size_t from = pass ? 0 : g_hint;
            std::size_t run = 0;
            for (std::size_t i = from; i < kPages; ++i) {
                run = g_used[i] ? 0 : run + 1;
                if (run == pages) {
                    found = i + 1 - pages;
                    break;
                }
            }
        }
        if (found == kPages) return nullptr;
        for (std::size_t i = 0; i < pages; ++i) g_used[found + i] = true;
        g_hint = found + pages;
        g_usedPages += pages;
        if (g_usedPages > g_peakPages) {
            // Every 2 MiB of new peak.
            const bool step = g_usedPages / 128 > g_peakPages / 128;
            g_peakPages = g_usedPages;
            if (step) {
                char line[96];
                std::snprintf(line, sizeof(line), "[NorthstarPS4] heap arena peak %zu KiB of %zu\n",
                    g_peakPages * (kPage / 1024), kArenaSize / 1024);
                sceKernelDebugOutText(0, line);
            }
        }
    }
    void* memory = g_base + found * kPage;
    std::memset(memory, 0, pages * kPage);
    return memory;
}

void Release(void* address, std::size_t length) noexcept {
    const std::size_t first = static_cast<std::size_t>(static_cast<unsigned char*>(address) - g_base) / kPage;
    const std::size_t pages = (length + kPage - 1) / kPage;
    Lock lock;
    for (std::size_t i = first; i < first + pages && i < kPages; ++i) {
        if (g_used[i]) --g_usedPages;
        g_used[i] = false;
    }
    if (first < g_hint) g_hint = first;
}

void Init() noexcept {
    if (g_base) return;
    void* area = mmap(nullptr, kArenaSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area != MAP_FAILED) g_base = static_cast<unsigned char*>(area);
}
} // namespace heaparena

extern "C" void* __mmap(void* address, std::size_t length, int protection, int flags, int fd, off_t offset) {
    if (!address && fd == -1 && (flags & MAP_ANONYMOUS) && !(flags & MAP_FIXED) &&
        protection == (PROT_READ | PROT_WRITE)) {
        if (void* memory = heaparena::Allocate(length)) return memory;
        if (heaparena::g_base && !heaparena::g_fullLogged) {
            heaparena::g_fullLogged = true;
            sceKernelDebugOutText(0, "[NorthstarPS4] heap arena full; falling back to mmap\n");
        }
    }
    return mmap(address, length, protection, flags, fd, offset);
}

extern "C" int __munmap(void* address, std::size_t length) {
    if (heaparena::Contains(address)) {
        heaparena::Release(address, length);
        return 0;
    }
    return munmap(address, length);
}

// The WriteBaselines failure call (runtime_netmessage_fixes.inl, baselinefix)
// is pointed at this thunk instead of Host_Error. The client whose server info
// is being written is at [rbp-0x50130] of the engine's frame, as a byte
// offset into the client array; it is passed on as the third argument.
extern "C" __attribute__((visibility("hidden"))) void (*ns_baseline_overflow_target)(
    const char* format, const char* table, long clientOffset) = nullptr;
extern "C" __attribute__((visibility("hidden"))) void ns_baseline_overflow_thunk();
asm(".text\n"
    ".p2align 4\n"
    ".globl ns_baseline_overflow_thunk\n"
    ".hidden ns_baseline_overflow_thunk\n"
    ".type ns_baseline_overflow_thunk, @function\n"
    "ns_baseline_overflow_thunk:\n"
    "    movq -0x50130(%rbp), %rdx\n"
    "    jmpq *ns_baseline_overflow_target(%rip)\n"
    ".size ns_baseline_overflow_thunk, . - ns_baseline_overflow_thunk\n");

// The reliable-fragment bound (runtime_netmessage_fixes.inl, fragmentfix)
// jumps here from engine+0x1a7ddd with the fragment's byte count in r9d. The
// overwritten `shl r9d, 3; lea rsi, [rbp-0x260]` runs here before resuming;
// a count past the 0x230-byte stack buffer drops the packet instead.
extern "C" __attribute__((visibility("hidden"))) std::uintptr_t ns_fragment_resume = 0;
extern "C" __attribute__((visibility("hidden"))) std::uintptr_t ns_fragment_drop = 0;
extern "C" __attribute__((visibility("hidden"))) std::uint32_t ns_fragment_dropped = 0;
extern "C" __attribute__((visibility("hidden"))) void ns_fragment_bound_thunk();
asm(".text\n"
    ".p2align 4\n"
    ".globl ns_fragment_bound_thunk\n"
    ".hidden ns_fragment_bound_thunk\n"
    ".type ns_fragment_bound_thunk, @function\n"
    "ns_fragment_bound_thunk:\n"
    "    cmpl $0x230, %r9d\n"
    "    ja 1f\n"
    "    shll $3, %r9d\n"
    "    leaq -0x260(%rbp), %rsi\n"
    "    jmpq *ns_fragment_resume(%rip)\n"
    "1:\n"
    "    lock incl ns_fragment_dropped(%rip)\n"
    "    jmpq *ns_fragment_drop(%rip)\n"
    ".size ns_fragment_bound_thunk, . - ns_fragment_bound_thunk\n");

namespace northstar::ps4 {
namespace {
constexpr std::size_t kMaxModules = 256;
constexpr std::uintptr_t kConVarConstructorVa = 0x205450;
constexpr std::uintptr_t kSvCheatsConstructorCallVa = 0x0dce52;
constexpr std::uint8_t kConVarConstructorPreimage[] = {
    0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xec, 0x10,
    0xc5, 0xf8, 0x57, 0xc0, 0x48, 0x8d, 0x05, 0x2d,
};
constexpr std::uint8_t kSvCheatsCallPreimage[] = {
    0x48, 0x8d, 0x35, 0x92, 0xb3, 0x25, 0x00, 0x4c,
    0x8d, 0x05, 0x95, 0xb3, 0x25, 0x00, 0x4c, 0x8d,
};
constexpr std::uintptr_t kClientRunUiScriptVa = 0x767b10;
constexpr std::uintptr_t kClientUiVmLoadVa = 0x767b64;
constexpr std::uintptr_t kClientScriptOwnerGlobalVa = 0x1afbfb8;
constexpr std::uintptr_t kClientRegisterSquirrelFuncVa = 0x67a3c0;
constexpr std::uintptr_t kClientRunUiScriptRegistrationVa = 0x2f1554;
constexpr std::uintptr_t kClientNativeRegistrationBlockVa = 0x2e7ef0;
constexpr std::uintptr_t kClientNativeRegistrationCallerVa = 0x2e1a15;
constexpr std::uintptr_t kClientRegistrationVmGlobalVa = 0x19d4fe8;
constexpr std::uintptr_t kClientFindUiFunctionVa = 0x6799f0;
constexpr std::uintptr_t kClientUiRegistrationStartupVa = 0x31e23f;
constexpr std::int32_t kClientUiTreeBExpectedCountA = 135;
constexpr std::int32_t kClientUiTreeBExpectedCountB = 15;
constexpr std::uint8_t kClientRunUiScriptPreimage[] = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,
    0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec,
};
constexpr std::uint8_t kClientUiVmLoadPreimage[] = {
    0x48, 0x8b, 0x05, 0x4d, 0x44, 0x39, 0x01, 0x31,
    0xd2, 0x31, 0xc9, 0x4c, 0x89, 0xfe, 0x48, 0x8b,
};
constexpr std::uint8_t kClientRegisterSquirrelFuncPreimage[] = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,
    0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec,
};
constexpr std::uint8_t kClientRunUiScriptRegistrationPreimage[] = {
    0x48, 0x8d, 0x35, 0x05, 0x23, 0x6e, 0x01, 0x31,
    0xd2, 0xb9, 0x01, 0x00, 0x00, 0x00, 0x45, 0x31,
};
constexpr std::uint8_t kClientNativeRegistrationBlockPreimage[] = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,
    0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x20, 0x8a,
};
constexpr std::uint8_t kClientNativeRegistrationCallerPreimage[] = {
    0x48, 0x8b, 0x3d, 0xcc, 0x35, 0x6f, 0x01, 0xe8,
    0xcf, 0x64, 0x00, 0x00, 0x4c, 0x8b, 0x35, 0xc0,
};
constexpr std::uint8_t kClientFindUiFunctionPreimage[] = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,
    0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec,
};
constexpr std::uint8_t kClientUiRegistrationStartupPreimage[] = {
    0x48, 0x8d, 0x35, 0xfa, 0x3f, 0xb2, 0x01, 0xe8,
    0x95, 0xf8, 0x35, 0x00, 0x48, 0x8b, 0x3d, 0x66,
};
// PS4 localize.prx (CUSA04013 2017-12-05 build). CLocalise::AddFile is called
// directly (this=rdi, fileName=rsi, pathId=rdx, includeFallbackSearchPaths=ecx);
// it resolves a %language% token internally and loads the file through the engine
// filesystem GAME search paths (which include /app0/r2, the staging overlay).
// The singleton instance pointer lives in .bss at kLocalizeInstanceVa and is
// returned by the trivial accessor at kLocalizeAccessorVa (`lea rax,[rip+...];
// ret`). Windows localize.dll AddFile (RVA 0x6D80) shares the same structure;
// see vendor/Northstar/launcher/primedev/client/modlocalisation.cpp for
// the equivalent PC hook that calls AddFile(path, nullptr, false).
constexpr std::uintptr_t kLocalizeAddFileVa = 0x5c60;
constexpr std::uintptr_t kLocalizeInstanceVa = 0x1d280;
constexpr std::uintptr_t kLocalizeAccessorVa = 0x4f90;
constexpr std::uint8_t kLocalizeAddFilePreimage[] = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,
    0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xe4,
};
constexpr std::uint8_t kLocalizeAccessorPreimage[] = {
    0x48, 0x8d, 0x05, 0xe9, 0x82, 0x01, 0x00, 0xc3,
};



void LogFormat(const char* format, ...) noexcept {
    char buffer[512]{};
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    sceKernelDebugOutText(0, buffer);
}

bool IsTarget(const char* name) noexcept {
    return name != nullptr &&
        (std::strstr(name, "engine.prx") != nullptr ||
         std::strstr(name, "engine.sprx") != nullptr ||
         std::strstr(name, "client.prx") != nullptr ||
         std::strstr(name, "client.sprx") != nullptr);
}

void LogModule(OrbisKernelModule handle, const OrbisKernelModuleInfo& info) noexcept {
    LogFormat("[NorthstarPS4] target module=%s handle=0x%x segments=%u\n",
        info.name, handle, info.segmentCount);
    const std::uint32_t count = info.segmentCount < 4 ? info.segmentCount : 4;
    for (std::uint32_t i = 0; i < count; ++i) {
        LogFormat(
            "[NorthstarPS4]   segment[%u] address=%p size=0x%x prot=0x%x\n",
            i, info.segmentInfo[i].address, info.segmentInfo[i].size,
            info.segmentInfo[i].prot);
    }
}

#include "runtime_hardware.inl"

bool ValidateEnginePreimage(
    std::uintptr_t engineBase, std::size_t engineSize, std::uintptr_t va,
    const std::uint8_t* expected, std::size_t expectedSize) noexcept {
    if (engineBase == 0 || va > engineSize || expectedSize > engineSize - va) return false;
    if (!CodeReadable(engineBase + va, expectedSize)) return false;
    return std::memcmp(reinterpret_cast<const void*>(engineBase + va), expected,
        expectedSize) == 0;
}

using namespace northstar::ps4::mods;
// The installed profile. /app0 is read-only on a PS4, so there it is copied
// over FTP into the app's writable storage; shadPS4 installs keep it in the
// game folder. A profile in /data wins when it has a mods folder.
const char* ProfileRoot() noexcept {
    static int dataProfile = -1;
    if (dataProfile < 0) {
        struct stat info{};
        dataProfile = stat("/data/northstar_ps4/R2Northstar/mods", &info) == 0 && S_ISDIR(info.st_mode) ? 1 : 0;
        LogFormat("[NorthstarPS4] mod profile: %s\n",
            dataProfile ? "/data/northstar_ps4/R2Northstar" : "/app0/R2Northstar");
    }
    return dataProfile ? "/data/northstar_ps4/R2Northstar" : "/app0/R2Northstar";
}

const char* ModsRoot() noexcept {
    return ProfileRoot()[1] == 'd' ? "/data/northstar_ps4/R2Northstar/mods" : "/app0/R2Northstar/mods";
}

bool ReadFileIntoBuffer(const char* path, char* buffer,
    std::size_t capacity, std::size_t& sizeOut) noexcept {
    const int fd = open(path, 0);
    if (fd < 0) return false;
    std::size_t used = 0;
    bool ok = true;
    while (used < capacity) {
        const ssize_t bytesRead = read(fd, buffer + used, capacity - used);
        if (bytesRead < 0) {
            ok = false;
            break;
        }
        if (bytesRead == 0) break;
        used += static_cast<std::size_t>(bytesRead);
    }
    close(fd);
    if (!ok || used >= capacity) return false;
    if (used < capacity) buffer[used] = '\0';
    else buffer[capacity - 1] = '\0';
    sizeOut = used;
    return true;
}

// PC -maxfoldersize: the per-mod save folder cap in bytes (default 50 MiB),
// read from ns_startup_args.txt; the copy in the user data folder wins over
// the game folder's.
std::uint64_t MaxSaveFolderSize() noexcept {
    static std::uint64_t cached = 0;
    if (cached) return cached;
    std::uint64_t size = kMaxSaveFolderSize;
    for (const char* file : {"/app0/ns_startup_args.txt", "/data/northstar_ps4/ns_startup_args.txt"}) {
        char text[2048];
        std::size_t length = 0;
        if (!ReadFileIntoBuffer(file, text, sizeof(text), length)) continue;
        std::string value;
        if (!startup::ArgValue(startup::SplitArgs(text), "-maxfoldersize", value)) continue;
        char* end = nullptr;
        const unsigned long long parsed = std::strtoull(value.c_str(), &end, 10);
        if (end && *end == '\0' && parsed > 0) {
            size = parsed;
            LogFormat("[NorthstarPS4] -maxfoldersize %llu from %s\n", parsed, file);
        }
    }
    cached = size;
    return cached;
}

bool ReadEnabledSettings(char* buffer, std::size_t capacity) noexcept {
    std::size_t size = 0;
    char profileSettings[64];
    std::snprintf(profileSettings, sizeof(profileSettings), "%s/enabledmods.json", ProfileRoot());
    const char* paths[] = {"/data/northstar_ps4/enabledmods.json", profileSettings};
    for (const char* path : paths) {
        struct stat info{};
        if (stat(path, &info) == 0) {
            if (!ReadFileIntoBuffer(path, buffer, capacity, size)) return false;
            const char* begin = JsonSkipWs(buffer);
            const char* end = JsonSkipValue(begin);
            return *begin == '{' && end > begin && end[-1] == '}' && *JsonSkipWs(end) == '\0';
        }
        if (errno != ENOENT) return false;
    }
    std::snprintf(buffer, capacity, "{}");
    return true;
}

// Downloaded mods, PC's R2Northstar/runtime/remote/mods. /app0 is read-only on
// hardware, so they live in the app's writable storage beside the other
// runtime files.
constexpr const char* kRemoteModsRoot = "/data/northstar_ps4/runtime/remote/mods";

// PC's "Do not load remote mods on first load" (ModManager::SearchFilesystemForMods):
// downloaded mods start disabled at every boot and are only switched on by the
// server browser, for the server that needs them, through NSReloadMods. After
// a reload their enabledmods.json entries apply like any other mod's.
bool g_modsReloaded = false;

bool ModEnabledNow(const char* settings, const ModInfo& mod, bool remote) noexcept {
    if (remote && !g_modsReloaded) return false;
    return IsModEnabled(settings, mod);
}

bool IsDirectory(const char* path) noexcept {
    struct stat info{};
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

void CollectModNamesLocked(ModDiscovery& discovery, bool includeDisabled) noexcept {
    discovery.count = 0;
    struct Found {
        std::string name, version, folder, dir;
        int loadPriority;
        bool remote;
    };
    std::vector<Found> found;
    static char enabled[kModJsonBufferSize];
    std::size_t size = 0;
    char path[kModDirCapacity + 16]{};
    if (!ReadEnabledSettings(enabled, sizeof(enabled))) {
        LogFormat("[NorthstarPS4] refusing mods: enabled settings are invalid or unreadable\n");
        return;
    }
    auto collectDir = [&](const char* folder, const char* dir, bool remote) {
        if (!IsModFolderName(folder)) return;
        std::snprintf(path, sizeof(path), "%s/mod.json", dir);
        static char json[kModJsonBufferSize];
        static ModInfo mod;
        mod = ModInfo{};
        if (!ReadFileIntoBuffer(path, json, sizeof(json), size) || !ParseModMetadata(json, mod)) {
            LogFormat("[NorthstarPS4] skipping invalid mod metadata: %s\n", path);
            return;
        }
        if (!includeDisabled && !ModEnabledNow(enabled, mod, remote)) {
            LogFormat("[NorthstarPS4] mod disabled: %s %s%s\n", mod.name, mod.version,
                remote && !g_modsReloaded ? " (downloaded; enabled per server)" : "");
            return;
        }
        found.push_back({mod.name, mod.version, folder, dir, mod.loadPriority, remote});
    };
    char localDirectory[kModDirCapacity]{};
    auto collect = [&](const char* folder) {
        if (!IsModFolderName(folder)) return;
        std::snprintf(localDirectory, sizeof(localDirectory), "%s/%s", ModsRoot(), folder);
        // Files beside the mods (the profile's profile-files.json) are not mods.
        if (!IsDirectory(localDirectory)) return;
        collectDir(folder, localDirectory, false);
    };
    // A remote folder is either a mod itself (ModWorkshop, or a copy of PC's
    // folder) or a Thunderstore package holding mods/<Name>/mod.json.
    if (DIR* remoteRoot = opendir(kRemoteModsRoot)) {
        while (struct dirent* entry = readdir(remoteRoot)) {
            // Package names ("<Team>-<Mod>-<Version>") may be longer than a
            // mod folder name; only the mods inside them are listed by name.
            if (entry->d_name[0] == '.') continue;
            char package[kModDirCapacity];
            const int n = std::snprintf(package, sizeof(package), "%s/%s", kRemoteModsRoot, entry->d_name);
            if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(package) || !IsDirectory(package)) continue;
            std::snprintf(path, sizeof(path), "%s/mod.json", package);
            struct stat info{};
            if (stat(path, &info) == 0) { collectDir(entry->d_name, package, true); continue; }
            char mods[kModDirCapacity];
            std::snprintf(mods, sizeof(mods), "%s/mods", package);
            DIR* inner = opendir(mods);
            if (!inner) continue;
            while (struct dirent* modEntry = readdir(inner)) {
                if (!IsModFolderName(modEntry->d_name)) continue;
                char modDir[kModDirCapacity];
                const int m = std::snprintf(modDir, sizeof(modDir), "%s/%s", mods, modEntry->d_name);
                if (m <= 0 || static_cast<std::size_t>(m) >= sizeof(modDir)) {
                    LogFormat("[NorthstarPS4] downloaded mod path too long: %s/%s\n", mods, modEntry->d_name);
                    continue;
                }
                if (IsDirectory(modDir)) collectDir(modEntry->d_name, modDir, true);
            }
            closedir(inner);
        }
        closedir(remoteRoot);
    }
    DIR* const dir = opendir(ModsRoot());
    if (dir != nullptr) {
        while (struct dirent* entry = readdir(dir)) collect(entry->d_name);
        closedir(dir);
    } else {
        // Emulator fallback only. Normal installs discover folders at each boot.
        LogFormat("[NorthstarPS4] opendir failed: %s; using staging index\n", ModsRoot());
        static char buffer[kModJsonBufferSize];
        std::snprintf(path, sizeof(path), "%s/.ns_mod_manifest", ModsRoot());
        if (ReadFileIntoBuffer(path, buffer, sizeof(buffer), size)) {
            char* line = buffer;
            while (*line) {
                char* newline = std::strchr(line, '\n');
                if (newline) *newline = '\0';
                const std::size_t length = std::strlen(line);
                if (length && line[length - 1] == '\r') line[length - 1] = '\0';
                collect(line);
                if (!newline) break;
                line = newline + 1;
            }
        }
    }
    // PC's ModManager::DisableMultipleModVersions: when one mod name is
    // enabled more than once (two versions installed, or a local copy beside
    // a downloaded one), every copy is left out rather than picking one.
    for (const auto& mod : found) {
        int copies = 0;
        for (const auto& other : found) copies += other.name == mod.name;
        if (!includeDisabled && copies > 1) {
            LogFormat("[NorthstarPS4] mod '%s' has several versions enabled; v%s left out (%s)\n", mod.name.c_str(),
                mod.version.c_str(), mod.dir.c_str());
            continue;
        }
        if (!InsertMod(discovery, mod.folder.c_str(), mod.loadPriority, mod.dir.c_str(), mod.remote))
            LogFormat("[NorthstarPS4] mod catalog capacity exceeded: %s\n", mod.dir.c_str());
    }
}

// The scan above reads into function-level static buffers, and it is called
// from the module tracker, the game's main thread (localisation at vgui init,
// VM creation) and UI natives. Two at once overwrote each other's buffers; one
// boot crashed in memcmp during the tracker's scan.
std::atomic_flag g_collectModNamesBusy = ATOMIC_FLAG_INIT;

void CollectModNames(ModDiscovery& discovery, bool includeDisabled = false) noexcept {
    while (g_collectModNamesBusy.test_and_set(std::memory_order_acquire)) sceKernelUsleep(100);
    CollectModNamesLocked(discovery, includeDisabled);
    g_collectModNamesBusy.clear(std::memory_order_release);
}

using ModFindVarFn = void* (*)(void*, const char*);
using ModConVarConstructorFn = void (*)(
    void*, const char*, const char*, int, const char*, void*);

// Each registered ConVar keeps its object and strings for the rest of the
// session: the engine's cvar list points at them. Each has its own allocation;
// the core Northstar mods alone declare 30 ConVars. `count` counts
// registrations.
struct ModConVarStorage {
    alignas(16) std::uint8_t object[0x90];
    char name[64];
    char value[64];
    char help[128];
};

void RegisterModConVars(const ModInfo& mod, std::int32_t& count,
    void* cvar, ModFindVarFn findVar,
    ModConVarConstructorFn constructor) noexcept {
    for (std::int32_t i = 0; i < mod.conVarCount; ++i) {
        const ModConVarInfo& info = mod.conVars[i];
        // Already there: a stock convar, or this mod's from before a reload.
        // PC keeps those too (ModManager::LoadMods).
        if (findVar(cvar, info.name) != nullptr) continue;
        auto* storage = new (std::nothrow) ModConVarStorage();
        if (!storage) {
            LogFormat("[NorthstarPS4] mod convar %s not registered: out of memory\n", info.name);
            return;
        }
        std::strncpy(storage->name, info.name, sizeof(storage->name) - 1);
        std::strncpy(storage->value, info.defaultValue, sizeof(storage->value) - 1);
        std::snprintf(storage->help, sizeof(storage->help), "Northstar PS4 mod convar (%s)", mod.name);
        // PC passes mod.json's Flags (a number, or names such as
        // ARCHIVE_PLAYERPROFILE, which saves the value in profile.cfg).
        const int flags = mods::ParseModConVarFlags(info.flags);
        constructor(storage->object, storage->name, storage->value, flags, storage->help, nullptr);
        void* registered = findVar(cvar, storage->name);
        LogFormat(
            "[NorthstarPS4] mod convar name=%s default=%s flags=%s (0x%x) result=%p success=%d\n",
            storage->name, storage->value, info.flags, flags, registered,
            registered == storage->object ? 1 : 0);
        ++count;
    }
}

// Kept for NSReloadMods, which registers the ConVars of newly enabled mods.
void* g_modConVarCvar = nullptr;
ModFindVarFn g_modConVarFindVar = nullptr;
ModConVarConstructorFn g_modConVarConstructor = nullptr;
std::int32_t g_modConVarSlot = 0;

void ProbeModMetadata(void* cvar, ModFindVarFn findVar,
    std::uintptr_t engineBase, std::size_t engineSize) noexcept {
    LogFormat("[NorthstarPS4] mod metadata probe start cvar=%p\n", cvar);
    static ModDiscovery discovery;
    CollectModNames(discovery);
    LogFormat("[NorthstarPS4] mod metadata discovered %d mod(s)\n",
        discovery.count);

    const bool constructorMatches = ValidateEnginePreimage(
        engineBase, engineSize, kConVarConstructorVa, kConVarConstructorPreimage,
        sizeof(kConVarConstructorPreimage));
    const bool callsiteMatches = ValidateEnginePreimage(
        engineBase, engineSize, kSvCheatsConstructorCallVa, kSvCheatsCallPreimage,
        sizeof(kSvCheatsCallPreimage));
    LogFormat("[NorthstarPS4] mod metadata gate constructor=%d callsite=%d\n",
        constructorMatches ? 1 : 0, callsiteMatches ? 1 : 0);
    if (!constructorMatches || !callsiteMatches) {
        LogFormat("[NorthstarPS4] mod metadata refused: profile preimage mismatch\n");
        return;
    }
    auto constructor = reinterpret_cast<ModConVarConstructorFn>(
        engineBase + kConVarConstructorVa);
    g_modConVarCvar = cvar;
    g_modConVarFindVar = findVar;
    g_modConVarConstructor = constructor;

    std::int32_t& conVarSlot = g_modConVarSlot;
    for (std::int32_t i = 0; i < discovery.count; ++i) {
        char path[kModDirCapacity + 16]{};
        std::snprintf(path, sizeof(path), "%s/mod.json", discovery.dirs[i]);
        static char jsonBuffer[kModJsonBufferSize];
        std::size_t jsonSize = 0;
        if (!ReadFileIntoBuffer(path, jsonBuffer,
                sizeof(jsonBuffer) - 1, jsonSize)) {
            LogFormat("[NorthstarPS4] mod metadata read failed: %s\n", path);
            continue;
        }
        const auto modHolder = std::make_unique<ModInfo>();
        ModInfo& mod = *modHolder;
        if (!ParseModMetadata(jsonBuffer, mod)) {
            LogFormat("[NorthstarPS4] mod metadata parse failed: %s\n", path);
            continue;
        }
        LogFormat(
            "[NorthstarPS4] mod %s version=%s priority=%d init=%s description=%s\n",
            mod.name, mod.version, mod.loadPriority, mod.initScript,
            mod.description);
        LogFormat("[NorthstarPS4] mod %s convars=%d scripts=%d uiScripts=%d\n",
            mod.name, mod.conVarCount, mod.scriptCount, mod.uiScriptCount);
        if (mod.conVarDeclared > mod.conVarCount)
            LogFormat("[NorthstarPS4] mod %s declares %d ConVars; only the first %d are registered\n", mod.name,
                mod.conVarDeclared, mod.conVarCount);
        for (std::int32_t s = 0; s < mod.conVarCount; ++s) {
            LogFormat(
                "[NorthstarPS4] mod %s convar[%d] name=%s default=%s flags=%s\n",
                mod.name, s, mod.conVars[s].name,
                mod.conVars[s].defaultValue, mod.conVars[s].flags);
        }
        for (std::int32_t s = 0; s < mod.uiScriptCount; ++s) {
            LogFormat("[NorthstarPS4] mod %s uiScript[%d]=%s\n",
                mod.name, s, mod.uiScripts[s]);
        }
        RegisterModConVars(mod, conVarSlot, cvar, findVar, constructor);
    }
    LogFormat("[NorthstarPS4] mod metadata probe complete convarsRegistered=%d\n",
        conVarSlot);
}
#include "runtime_auth.inl"

void ProbeCvarInterface(
    OrbisKernelModule vstdlibHandle, std::uintptr_t engineBase,
    std::size_t engineSize) noexcept {
    using CreateInterfaceFn = void* (*)(const char*, int*);
    using FindVarFn = void* (*)(void*, const char*);

    void* createInterfaceAddress = nullptr;
    const int dlsymResult =
        sceKernelDlsym(static_cast<int32_t>(vstdlibHandle), "CreateInterface",
            &createInterfaceAddress);
    LogFormat("[NorthstarPS4] cvar probe dlsymResult=0x%x CreateInterface=%p vstdlibHandle=0x%x\n",
        dlsymResult, createInterfaceAddress, vstdlibHandle);
    if (dlsymResult != 0 || createInterfaceAddress == nullptr) return;

    auto createInterface = reinterpret_cast<CreateInterfaceFn>(createInterfaceAddress);
    int interfaceResult = -1;
    void* cvar = createInterface("VEngineCvar007", &interfaceResult);
    LogFormat("[NorthstarPS4] cvar probe interface=%p result=%d\n",
        cvar, interfaceResult);
    if (cvar == nullptr) return;

    auto vtable = *reinterpret_cast<void***>(cvar);
    if (vtable == nullptr || vtable[16] == nullptr) {
        LogFormat("[NorthstarPS4] cvar probe invalid vtable\n");
        return;
    }

    auto findVar = reinterpret_cast<FindVarFn>(vtable[16]);
    void* svCheats = findVar(cvar, "sv_cheats");
    LogFormat("[NorthstarPS4] cvar probe vtable=%p FindVar[16]=%p sv_cheats=%p\n",
        vtable, vtable[16], svCheats);
    ProbeAuthConVars(cvar, findVar, engineBase, engineSize);
    ApplyAtlasIdentity(cvar, findVar);
    AllowMultiplayerMenu(cvar, findVar);
    CaptureServerFilter(cvar, findVar);
    // Always validated and resolved now: ns_allow_team_change and
    // ns_has_agreed_to_send_token below are unconditional, proven-required
    // registrations, not just the diagnostic/experimental ones.
    const bool constructorMatches = ValidateEnginePreimage(
        engineBase, engineSize, kConVarConstructorVa, kConVarConstructorPreimage,
        sizeof(kConVarConstructorPreimage));
    const bool callsiteMatches = ValidateEnginePreimage(
        engineBase, engineSize, kSvCheatsConstructorCallVa, kSvCheatsCallPreimage,
        sizeof(kSvCheatsCallPreimage));
    LogFormat("[NorthstarPS4] convar mutation gate base=%p size=0x%zx constructor=%d callsite=%d\n",
        reinterpret_cast<void*>(engineBase), engineSize,
        constructorMatches ? 1 : 0, callsiteMatches ? 1 : 0);
    if (!constructorMatches || !callsiteMatches) {
        LogFormat("[NorthstarPS4] convar mutation refused: profile preimage mismatch\n");
        return;
    }

    using ConVarConstructorFn = void (*)(
        void*, const char*, const char*, int, const char*, void*);
    auto constructor = reinterpret_cast<ConVarConstructorFn>(
        engineBase + kConVarConstructorVa);

    LogFormat("[NorthstarPS4] diagnostic convar disabled at build time\n");

    // ns_allow_team_change and ns_has_agreed_to_send_token are always
    // registered (not build-flag-gated) because they are proven-required
    // for basic UI functionality, not experimental: the shipped
    // ui/menu_ingame.nut and ui/menu_main.nut / ui/panel_mainmenu.nut
    // unconditionally call GetConVarBool()/GetConVarInt() on these, and the
    // engine throws a blocking "[UI] ConVar ... is not valid" dialog when
    // either is missing (seen for ns_allow_team_change, then
    // ns_has_agreed_to_send_token, joining a server). They are registered in
    // every build; the -EnableTeamChangesConVar build flag is redundant.
    alignas(16) static std::uint8_t teamChangesConVar[0x90]{};
    void* teamChangesRegistered = findVar(cvar, "ns_allow_team_change");
    if (teamChangesRegistered == nullptr) {
        constructor(teamChangesConVar, "ns_allow_team_change", "0", 0,
            "Allow players to change teams", nullptr);
        teamChangesRegistered = findVar(cvar, "ns_allow_team_change");
    }
    LogFormat("[NorthstarPS4] team changes convar registration result=%p expected=%p success=%d default=0 flags=0\n",
        teamChangesRegistered, teamChangesConVar,
        teamChangesRegistered == teamChangesConVar ? 1 : 0);

    // ns_has_agreed_to_send_token: NorthstarLauncher registers this as an
    // int ConVar with string default "0" (== NOT_DECIDED_TO_SEND_TOKEN in
    // its client/clientauthhooks.cpp; 1 == agreed, 2 == disagreed), flag
    // FCVAR_ARCHIVE_PLAYERPROFILE on PC. Registered here with flags=0 until
    // PS4 flag-bit semantics are verified, matching the existing mod-convar
    // convention (see ProbeModMetadata's ARCHIVE_PLAYERPROFILE note).
    //
    // PS4-only default override: defaulted to "1"
    // (NS_AGREED_TO_SEND_TOKEN) instead of upstream's "0". Live testing
    // showed ui/menu_main.nut's NorthstarMasterServerAuthDialog(), the
    // dialog shown when this convar is unset, does not respond to any
    // keyboard, mouse, or controller input on this port (confirmed: no
    // hover/click/keypress reaches it at all, including the native
    // toggleconsole bind that is otherwise input-independent of the UI
    // focus system) -- so the dialog is a hard blocker with no way to
    // dismiss it. Pre-agreeing here skips the dialog entirely (see
    // menu_main.nut's `if ( !GetConVarBool( "ns_has_agreed_to_send_token" ) )
    // NorthstarMasterServerAuthDialog()` gate) so players can get past the
    // main menu. With this default every player is opted in to sending their
    // token to the Northstar master server without being asked.
    alignas(16) static std::uint8_t agreedToSendTokenConVar[0x90]{};
    void* agreedToSendTokenRegistered = findVar(cvar, "ns_has_agreed_to_send_token");
    if (agreedToSendTokenRegistered == nullptr) {
        constructor(agreedToSendTokenConVar, "ns_has_agreed_to_send_token", "1", 0,
            "whether the user has agreed to send their origin token to the northstar masterserver",
            nullptr);
        agreedToSendTokenRegistered = findVar(cvar, "ns_has_agreed_to_send_token");
    }
    LogFormat("[NorthstarPS4] ns_has_agreed_to_send_token convar registration result=%p expected=%p success=%d default=1 flags=0\n",
        agreedToSendTokenRegistered, agreedToSendTokenConVar,
        agreedToSendTokenRegistered == agreedToSendTokenConVar ? 1 : 0);

    // ns_auth_allow_insecure: a server-side Northstar convar the *client* UI
    // also reads. `ui/atlas_auth.nut` and `ui/panel_mainmenu.nut` both call
    // `GetConVarBool("ns_auth_allow_insecure")`, and on this build that lookup
    // raised `SCRIPT ERROR: [UI] ConVar ns_auth_allow_insecure is not valid`.
    // It only began firing once master-server authentication started reporting
    // true, because until then the surrounding branches short-circuited before
    // reaching it. Registered with upstream's default of "0" so the client
    // behaves as an ordinary authenticated client rather than skipping checks.
    alignas(16) static std::uint8_t authAllowInsecureConVar[0x90]{};
    void* authAllowInsecureRegistered = findVar(cvar, "ns_auth_allow_insecure");
    if (authAllowInsecureRegistered == nullptr) {
        constructor(authAllowInsecureConVar, "ns_auth_allow_insecure", "0", 0,
            "Skip player authentication checks", nullptr);
        authAllowInsecureRegistered = findVar(cvar, "ns_auth_allow_insecure");
    }
    LogFormat("[NorthstarPS4] ns_auth_allow_insecure convar registration result=%p expected=%p success=%d default=0 flags=0\n",
        authAllowInsecureRegistered, authAllowInsecureConVar,
        authAllowInsecureRegistered == authAllowInsecureConVar ? 1 : 0);

    ProbeModMetadata(cvar, findVar, engineBase, engineSize);
}
void ProbeUiVm(std::uintptr_t clientBase, std::size_t clientSpan) noexcept {
    const bool runUiScriptMatches = ValidateEnginePreimage(
        clientBase, clientSpan, kClientRunUiScriptVa,
        kClientRunUiScriptPreimage, sizeof(kClientRunUiScriptPreimage));
    const bool uiVmLoadMatches = ValidateEnginePreimage(
        clientBase, clientSpan, kClientUiVmLoadVa,
        kClientUiVmLoadPreimage, sizeof(kClientUiVmLoadPreimage));
    LogFormat("[NorthstarPS4] UI VM probe gate base=%p span=0x%zx runUiScript=%d uiVmLoad=%d\n",
        reinterpret_cast<void*>(clientBase), clientSpan,
        runUiScriptMatches ? 1 : 0, uiVmLoadMatches ? 1 : 0);
    if (!runUiScriptMatches || !uiVmLoadMatches ||
        kClientScriptOwnerGlobalVa + sizeof(void*) > clientSpan) {
        LogFormat("[NorthstarPS4] UI VM probe refused: client profile mismatch\n");
        return;
    }

    void* previousOwner = reinterpret_cast<void*>(~std::uintptr_t{0});
    void* previousUiVm = reinterpret_cast<void*>(~std::uintptr_t{0});
    auto ownerSlot = reinterpret_cast<void**>(
        clientBase + kClientScriptOwnerGlobalVa);
    for (std::uint32_t attempt = 0; attempt < 600; ++attempt) {
        void* owner = *ownerSlot;
        void* uiVm = owner != nullptr
            ? *reinterpret_cast<void**>(reinterpret_cast<std::uintptr_t>(owner) + 8)
            : nullptr;
        if (owner != previousOwner || uiVm != previousUiVm) {
            LogFormat("[NorthstarPS4] UI VM probe attempt=%u owner=%p uiVm=%p\n",
                attempt, owner, uiVm);
            previousOwner = owner;
            previousUiVm = uiVm;
        }
        if (uiVm != nullptr) {
            auto fields = reinterpret_cast<const std::uintptr_t*>(uiVm);
            for (std::uint32_t field = 0; field < 16; ++field) {
                LogFormat("[NorthstarPS4] UI VM candidate field[%u]=%p\n",
                    field, reinterpret_cast<void*>(fields[field]));
            }
            const bool registerMatches = ValidateEnginePreimage(
                clientBase, clientSpan, kClientRegisterSquirrelFuncVa,
                kClientRegisterSquirrelFuncPreimage,
                sizeof(kClientRegisterSquirrelFuncPreimage));
            const bool exemplarMatches = ValidateEnginePreimage(
                clientBase, clientSpan, kClientRunUiScriptRegistrationVa,
                kClientRunUiScriptRegistrationPreimage,
                sizeof(kClientRunUiScriptRegistrationPreimage));
            LogFormat("[NorthstarPS4] UI registration probe sqvm=%p register=%d exemplar=%d\n",
                reinterpret_cast<void*>(fields[10]), registerMatches ? 1 : 0,
                exemplarMatches ? 1 : 0);
            const bool blockMatches = ValidateEnginePreimage(
                clientBase, clientSpan, kClientNativeRegistrationBlockVa,
                kClientNativeRegistrationBlockPreimage,
                sizeof(kClientNativeRegistrationBlockPreimage));
            const bool callerMatches = ValidateEnginePreimage(
                clientBase, clientSpan, kClientNativeRegistrationCallerVa,
                kClientNativeRegistrationCallerPreimage,
                sizeof(kClientNativeRegistrationCallerPreimage));
            void* registrationVm = *reinterpret_cast<void**>(
                clientBase + kClientRegistrationVmGlobalVa);
            LogFormat("[NorthstarPS4] UI registration block vm=%p uiVm=%p same=%d block=%d caller=%d\n",
                registrationVm, uiVm, registrationVm == uiVm ? 1 : 0,
                blockMatches ? 1 : 0, callerMatches ? 1 : 0);

            LogFormat("[NorthstarPS4] UI VM candidate discovered owner=%p uiVm=%p\n",
                owner, uiVm);
            return;
        }
        sceKernelUsleep(100000);
    }
    LogFormat("[NorthstarPS4] UI VM probe timed out\n");
}
namespace {
using FsOpenFn = void* (*)(void*, const char*, const char*, const char*, std::int64_t);
using FsReadFn = std::int32_t (*)(void*, void*, std::int32_t, void*);
using FsCloseFn = void (*)(void*, void*);

// Mod search-path overlay. The game's IBaseFileSystem secondary vtable lives
// at fs+8 and the engine dispatches open/read/close through it (slot 2 = open,
// 0 = read, 3 = close). The whole vtable is copied into writable memory, slot 2
// swapped for a resolution hook, and fs+8 repointed. The hook serves a file
// from the enabled mods' R2Northstar/mods/<Name>/mod folders first (highest
// LoadPriority wins, as PC's AddSearchPath where the last-registered path
// wins), then falls through to the engine's own search paths (loose /app0/r2
// and VPK mounts).
constexpr std::size_t kFsVtableCopySlots = 256;

std::uintptr_t g_fsVtableCopy[kFsVtableCopySlots]{};

// Every file under every mod root, indexed when the overlay is built.
//
// Nearly every file the engine asks for is a stock file no mod ships, so
// trying `open()` on each mod root per request fails tens of thousands of times
// a session, each a host syscall, while a map loads. PC Northstar indexes mod
// files up front for the same reason (ModManager's file map). With ~800 files
// across 6 roots, failed opens per session drop from ~55,000 to ~100 and boot
// to the Northstar lobby takes about 20 s less.
//
// Keys are lowercased, as Windows (shadPS4's host) matches paths. A sorted
// vector rather than a map. shadPS4 builds before ca89b01 crash on leaving a
// map far more often with the index on.
constexpr bool kModFileIndexEnabled = true;
// `key` is the lower-case path matched against requests; `path` is the
// file's own spelling, which is what gets opened. A PS4's /data is
// case-sensitive: Northstar.Client asks for resource/UI/menus/panels/
// mod_setting.res, which shadPS4 on Windows finds and a PS4 does not.
struct ModFileEntry { std::string key; std::int32_t root; std::string path; };

// The enabled mods' roots and file index, as one immutable snapshot. File
// opens arrive on several engine threads, and NSReloadMods replaces the set
// of mods while they run, so readers take the pointer once and use only that
// snapshot; a reload publishes a new one. Replaced snapshots are leaked on
// purpose: an open already in flight may still be reading one, and a reload
// happens a handful of times per session at most.
struct ModOverlay {
    std::vector<std::string> dirs;   // mod directory (holds mod.json), ascending priority
    std::vector<std::string> roots;  // dirs[i] + "/mod", the search path
    std::vector<ModFileEntry> index;
    bool indexed = false;
};
std::atomic<const ModOverlay*> g_modOverlay{nullptr};

const ModOverlay* CurrentModOverlay() noexcept { return g_modOverlay.load(std::memory_order_acquire); }
std::int32_t ModRootCount() noexcept {
    const ModOverlay* overlay = CurrentModOverlay();
    return overlay ? static_cast<std::int32_t>(overlay->roots.size()) : 0;
}

std::string ModFileKey(const char* normalized) {
    std::string key(normalized);
    for (auto& c : key)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return key;
}

void IndexModDirectory(std::vector<ModFileEntry>& index, std::int32_t root, const std::string& absolute,
    const std::string& relative, int depth) noexcept {
    if (depth > 16) return;
    DIR* dir = opendir(absolute.c_str());
    if (!dir) return;
    while (dirent* entry = readdir(dir)) {
        if (!std::strcmp(entry->d_name, ".") || !std::strcmp(entry->d_name, "..")) continue;
        const std::string childAbsolute = absolute + "/" + entry->d_name;
        const std::string childRelative = relative.empty() ? std::string(entry->d_name)
                                                           : relative + "/" + entry->d_name;
        struct stat info{};
        if (stat(childAbsolute.c_str(), &info) != 0) continue;
        if (S_ISDIR(info.st_mode)) IndexModDirectory(index, root, childAbsolute, childRelative, depth + 1);
        else index.push_back({ModFileKey(childRelative.c_str()), root, childRelative});
    }
    closedir(dir);
}

// A snapshot of the currently enabled mods. The caller publishes it.
ModOverlay* BuildModOverlay() noexcept {
    static ModDiscovery discovery;
    CollectModNames(discovery);
    auto* overlay = new ModOverlay;
    for (std::int32_t i = 0; i < discovery.count; ++i) {
        overlay->dirs.emplace_back(discovery.dirs[i]);
        overlay->roots.push_back(overlay->dirs.back() + "/mod");
        LogFormat("[NorthstarPS4] fs overlay mod root[%d]=%s\n", i, overlay->roots.back().c_str());
    }
    if (!kModFileIndexEnabled) return overlay;
    auto& index = overlay->index;
    for (std::size_t root = 0; root < overlay->roots.size(); ++root)
        IndexModDirectory(index, static_cast<std::int32_t>(root), overlay->roots[root], std::string(), 0);
    // Highest root (priority) first within each key, then keep only that one.
    std::sort(index.begin(), index.end(),
        [](const ModFileEntry& a, const ModFileEntry& b) {
            return a.key != b.key ? a.key < b.key : a.root > b.root;
        });
    index.erase(std::unique(index.begin(), index.end(),
        [](const ModFileEntry& a, const ModFileEntry& b) { return a.key == b.key; }),
        index.end());
    overlay->indexed = true;
    LogFormat("[NorthstarPS4] mod file index: %zu files across %zu roots\n",
        index.size(), overlay->roots.size());
    return overlay;
}

// The highest-priority root in `overlay` that ships `normalized`, or -1. Falls
// back to trying each root if the index was not built, so a failure there can
// only cost speed, never mods.
const ModFileEntry* FindModFileEntry(const ModOverlay& overlay, const char* normalized) noexcept {
    const std::string key = ModFileKey(normalized);
    auto it = std::lower_bound(overlay.index.begin(), overlay.index.end(), key,
        [](const ModFileEntry& entry, const std::string& k) { return entry.key < k; });
    return (it != overlay.index.end() && it->key == key) ? &*it : nullptr;
}

std::int32_t FindModFileRoot(const ModOverlay& overlay, const char* normalized) noexcept {
    if (!overlay.indexed) {
        for (std::int32_t i = static_cast<std::int32_t>(overlay.roots.size()) - 1; i >= 0; --i) {
            char candidate[384];
            const int n = std::snprintf(candidate, sizeof(candidate), "%s/%s", overlay.roots[i].c_str(), normalized);
            if (n < 0 || static_cast<std::size_t>(n) >= sizeof(candidate)) continue;
            const int fd = open(candidate, O_RDONLY);
            if (fd < 0) continue;
            close(fd);
            return i;
        }
        return -1;
    }
    const ModFileEntry* entry = FindModFileEntry(overlay, normalized);
    return entry ? entry->root : -1;
}

// The absolute path of the mod file that wins for `normalized`, if any
// enabled mod ships it.
bool ResolveModFile(const char* normalized, char* out, std::size_t capacity) noexcept {
    const ModOverlay* overlay = CurrentModOverlay();
    if (!overlay) return false;
    std::int32_t root = -1;
    const char* path = normalized;
    if (overlay->indexed) {
        const ModFileEntry* entry = FindModFileEntry(*overlay, normalized);
        if (entry) {
            root = entry->root;
            path = entry->path.c_str();
        }
    } else {
        root = FindModFileRoot(*overlay, normalized);
    }
    if (root < 0) return false;
    const int n = std::snprintf(out, capacity, "%s/%s", overlay->roots[root].c_str(), path);
    return n > 0 && static_cast<std::size_t>(n) < capacity;
}
FsOpenFn g_originalFsOpen = nullptr;
using FsOpenExFn = void* (*)(void*, const char*, const char*, std::uint32_t, const char*, char**);
FsOpenExFn g_originalFsOpenEx = nullptr;
using FsReadCacheFn = bool (*)(void*, const char*, void*);
FsReadCacheFn g_originalFsReadCache = nullptr;
std::uintptr_t g_primaryFsTable[168]{};
bool g_fsHookInstalled = false;


std::size_t NormalizeRequestedPath(const char* in, char* out, std::size_t capacity) noexcept {
    if (capacity == 0) return 0;
    out[0] = '\0';
    if (!in || *in == '/' || *in == '\\' || std::strchr(in, ':')) return 0;
    std::size_t n = 0;
    for (; *in; ++in) {
        if (n + 1 >= capacity) { out[0] = '\0'; return 0; }
        out[n++] = *in == '\\' ? '/' : *in;
    }
    out[n] = '\0';
    const char* segment = out;
    while (*segment) {
        const char* end = std::strchr(segment, '/');
        const std::size_t length = end ? static_cast<std::size_t>(end - segment) : std::strlen(segment);
        if (length == 0 || (length == 1 && segment[0] == '.') ||
            (length == 2 && segment[0] == '.' && segment[1] == '.')) {
            out[0] = '\0'; return 0;
        }
        if (!end) break;
        segment = end + 1;
    }
    return n;
}

bool IsKeyValuePatched(const char* normalized) noexcept;  // runtime_keyvalues.inl
bool ParticleManifestPath(const char* normalized) noexcept;  // runtime_particles.inl

bool ModReadFromCache(void* self, const char* fileName, void* result) noexcept {
    char normalized[256]{};
    if (NormalizeRequestedPath(fileName, normalized, sizeof(normalized))) {
        if (!std::strcmp(normalized, "cfg/server/persistent_player_data_version_929.pdef")) return false;
        if (ParticleManifestPath(normalized)) {
            LogFormat("[NorthstarPS4] bypass cached particles manifest\n");
            return false;
        }
        // A KeyValues patch lives in the mod's keyvalues/ folder, not its
        // search path, so the check below misses it and the cache would hand
        // back the vanilla file without ever reaching the merge in OpenEx.
        if (IsKeyValuePatched(normalized)) {
            LogFormat("[NorthstarPS4] bypass cached keyvalues file: %s\n", normalized);
            return false;
        }
        const ModOverlay* overlay = CurrentModOverlay();
        if (overlay && FindModFileRoot(*overlay, normalized) >= 0) {
            LogFormat("[NorthstarPS4] bypass cached mod file: %s\n", normalized);
            return false;
        }
    }
    return g_originalFsReadCache(self, fileName, result);
}

constexpr const char* kRuntimeRson = "/data/northstar_ps4/scripts.rson";
FsReadFn g_originalFsRead = nullptr;
FsCloseFn g_originalFsClose = nullptr;
using FsSizeFn = std::uint64_t (*)(void*, const char*, const char*);
FsSizeFn g_originalFsSize = nullptr;

std::uintptr_t g_runtimeClientBase = 0;
std::size_t g_runtimeClientSpan = 0;
bool g_runtimeManifestGenerated = false;

// Defined in runtime_http.inl, which is included further down under a superset
// of this block's guards. The server-list natives in the UI API need them.
bool InitHttpTransport() noexcept;
bool HttpGet(const char* url, char* out, std::size_t capacity, int& status) noexcept;
bool HttpPost(const char* url, char* out, std::size_t capacity, int& status) noexcept;
bool HttpGetWithHeader(const char* url, const char* headerName, const char* headerValue, char* out,
    std::size_t capacity, int& status) noexcept;
using HttpChunkFn = bool (*)(const void* data, std::size_t size, void* user);
bool HttpStream(const char* url, HttpChunkFn onChunk, void* user, std::uint64_t& contentLength,
    int& status, const std::atomic<bool>* cancel) noexcept;
// Defined in runtime_mod_reload.inl, which needs the file overlay, VPK and
// KeyValues code below.
void ReloadModState() noexcept;
// CBaseClient::Disconnect (engine+0xd75f0), found by runtime_concommands.inl;
// g_disconnectClient is set by runtime_persistence.inl once the client array
// is located. Both are needed by SERVER natives in the UI API.
using ClientDisconnectFn = void (*)(void* client, int unknownButAlways1, const char* format, ...);
ClientDisconnectFn g_clientDisconnect = nullptr;
bool (*g_disconnectClient)(int client, const char* reason) noexcept = nullptr;
// The client's UID string (PC's m_UID), or null for an empty slot; set with
// g_disconnectClient.
const char* (*g_clientUid)(int client) noexcept = nullptr;
// A client's userinfo convar (PC: m_ConVars->GetString), or the fallback with
// *found false when it is not set; set with g_disconnectClient.
const char* (*g_clientUserInfo)(int client, const char* key, const char* fallback, bool* found) noexcept = nullptr;
// Prints to a client's console (PC: CGameClient::ClientPrintf); set with
// g_disconnectClient.
bool (*g_clientPrint)(int client, const char* message) noexcept = nullptr;
// Set by runtime_atlas_server.inl: moves out the pdata Atlas sent for a player
// who connected with its token (false when there is none), and writes a
// player's pdata back to Atlas. Used by runtime_persistence.inl.
bool (*g_takeRemotePdata)(int client, std::uint64_t uid, std::string& pdata) noexcept = nullptr;
bool (*g_writeRemotePdata)(int client, std::uint64_t uid, const std::string& pdata,
    const char* reason) noexcept = nullptr;
// Set by runtime_atlas_server.inl: whether a pdata write is in flight
// (NSIsWritingPlayerPersistence).
bool (*g_remotePdataWriting)() noexcept = nullptr;
// Set by runtime_atlas_server.inl: records the host's own Atlas session
// (auth_with_self), so the host's connect to its own server installs its save.
void (*g_addSelfAuthRecord)(std::uint64_t uid, const std::string& token, const std::string& pdata) noexcept = nullptr;
// Defined in runtime_persistence.inl: writes a connected player's installed
// Atlas save (NSEarlyWritePlayerPersistenceForLeave).
bool WriteRemoteSave(int client, const char* reason, bool keep) noexcept;
// Defined in runtime_chat.inl: the player entity for an entity index.
void* ServerPlayerByIndex(int index) noexcept;
// The engine's ClientSayText (engine+0x473e0), set by runtime_concommands.inl.
using ClientSayTextFn = void (*)(void* self, const char* message, std::uint64_t isIngameChat, bool isTeamChat);
ClientSayTextFn g_clientSayText = nullptr;
// ClientSayText's in-game branch reads the local client state through the
// pointer at engine+0x9f9618 without checking it; it is null outside a match
// (a `say` from the main menu faulted at engine+0x47495). Callers check it.
std::uintptr_t g_clientStateSlot = 0;
// runtime_chat.inl (included with the SERVER VM code): the vanilla send.
bool ServerChatSend(int playerIndex, const char* text, bool isTeam) noexcept;
bool ServerChatBroadcast(int fromPlayerIndex, int toPlayerIndex, const char* text, bool isTeam, bool isDead,
    int messageType) noexcept;
bool SendChat(const char* text, bool isTeam) noexcept {
    if (!g_clientSayText || !g_clientStateSlot || !*reinterpret_cast<void**>(g_clientStateSlot)) return false;
    g_clientSayText(nullptr, text, 1, isTeam);
    return true;
}
#include "runtime_ui_api.inl"
#include "runtime_script_print.inl"
#include "runtime_ui_callbacks.inl"
#include "runtime_chat_ui.inl"
#include "runtime_game_console.inl"

// The constants PC defines in every VM (squirrel.cpp VMCreated): VANILLA,
// NS_VERSION_*, MAX_FOLDER_SIZE and the mods' dependency constants
// (mod_dependencies.h). Read again for each VM, so a reload's enabled set
// applies to the VMs it rebuilds.
std::vector<std::pair<std::string, std::int64_t>> ScriptConstants(const char* vmName) noexcept {
    std::vector<std::pair<std::string, std::int64_t>> values = {
        {"VANILLA", 0}, {"NS_VERSION_MAJOR", 0}, {"NS_VERSION_MINOR", 1}, {"NS_VERSION_PATCH", 0},
        {"NS_VERSION_DEV", 1}, {"MAX_FOLDER_SIZE", static_cast<std::int64_t>(MaxSaveFolderSize() / 1024)}};
    static ModDiscovery all;
    CollectModNames(all, true);
    static char settings[kModJsonBufferSize];
    std::strcpy(settings, "{}");
    ReadEnabledSettings(settings, sizeof(settings));
    std::vector<ModDependencyInfo> mods;
    for (int i = 0; i < all.count; ++i) {
        static char json[kModJsonBufferSize];
        static ModInfo info;
        char path[256];
        std::size_t size = 0;
        std::snprintf(path, sizeof(path), "%s/mod.json", all.dirs[i]);
        if (!ReadFileIntoBuffer(path, json, sizeof(json), size) || !ParseModMetadata(json, info)) continue;
        ModDependencyInfo mod;
        mod.name = info.name;
        mod.enabled = ModEnabledNow(settings, info, all.remote[i]);
        ParseModDependencies(json, mod);
        mods.push_back(std::move(mod));
    }
    const auto dependencies = ResolveDependencyConstants(mods);
    for (const auto& conflict : dependencies.conflicts)
        LogFormat("[NorthstarPS4] %s dependency constant conflict: %s\n", vmName, conflict.c_str());
    for (const auto& value : dependencies.values) {
        LogFormat("[NorthstarPS4] %s dependency constant %s = %lld\n", vmName, value.first.c_str(),
            static_cast<long long>(value.second));
        values.push_back(value);
    }
    return values;
}

bool RegisterRuntimeConstants(void* owner, int context) noexcept {
    const auto base = g_runtimeClientBase;
    constexpr std::uint8_t internBytes[] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x83,0xec};
    if (!ValidateEnginePreimage(base, g_runtimeClientSpan, 0x6a96a0, internBytes, sizeof(internBytes))) return false;
    constexpr std::uint8_t insertBytes[] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x83,0xec};
    if (!ValidateEnginePreimage(base, g_runtimeClientSpan, 0x6ab3e0, insertBytes, sizeof(insertBytes))) return false;
    constexpr std::uint8_t constTableBytes[] = {0x49,0x8b,0x55,0x08,0x8b,0x4a,0x68,0x48,0x8b,0x42,0x50,0x8d,0x71,0x01,0x48,0xc1,0xe1,0x04,0x89,0x72,0x68,0x48,0x8b,0x72,0x70,0xf6,0x80,0xdb,0x40,0x00,0x00,0x08};
    if (!ValidateEnginePreimage(base, g_runtimeClientSpan, 0x6759d2, constTableBytes, sizeof(constTableBytes))) return false;
    if (kClientScriptOwnerGlobalVa + sizeof(void*) > g_runtimeClientSpan) return false;
    void* vm = owner ? *reinterpret_cast<void**>(reinterpret_cast<char*>(owner) + 8) : nullptr;
    void* shared = vm ? *reinterpret_cast<void**>(reinterpret_cast<char*>(vm) + 0x50) : nullptr;
    if (!shared) { LogFormat("[NorthstarPS4] constants not ready owner=%p vm=%p\n", owner, vm); return false; }

    // Install the script print sink before anything else can fail: script
    // output is the only diagnostic channel mods have, and it is worth having
    // even when constant or native registration below goes wrong.
    InstallScriptPrint(shared, context == uiapi::kCtxUi ? "UI" : "CLIENT");

    void* strings = *reinterpret_cast<void**>(reinterpret_cast<char*>(shared) + 0x4048);
    void* constants = *reinterpret_cast<void**>(reinterpret_cast<char*>(shared) + 0x40e0);
    const auto tag = *reinterpret_cast<std::uint32_t*>(reinterpret_cast<char*>(shared) + 0x40d8);
    LogFormat("[NorthstarPS4] constants table vm=%p shared=%p table=%p tag=%x\n", vm, shared, constants, tag);
    if (!strings || !constants || tag != 0xa000020) return false;
    using InternFn = void* (*)(void*, const char*, std::int32_t);
    using InsertFn = bool (*)(void*, const void*, const void*);
    auto intern = reinterpret_cast<InternFn>(base + 0x6a96a0);
    auto insert = reinterpret_cast<InsertFn>(base + 0x6ab3e0);
    for (const auto& constant : ScriptConstants(context == uiapi::kCtxUi ? "UI" : "CLIENT")) {
        const struct { const char* name; std::int64_t value; } entry = {constant.first.c_str(), constant.second};
        void* keyString = intern(strings, entry.name, -1);
        if (!keyString) return false;
        // SQString::Create (0x6a96a0) never writes the shared-state back-pointer
        // at string+0x18, and it does not take a reference. Every engine caller
        // does both itself immediately afterwards (sq_pushstring 0x682e00, the
        // script-function lookup 0x685cf0, the native registrar 0x684630).
        // Omitting it leaves the key unowned with a garbage +0x18, and the
        // table's release path at VM teardown dereferences string+0x18 and then
        // sharedState+0x4048, faulting inside SQString release at VA 0x69f6e4.
        // Latent until a VM was actually destroyed: the UI VM outlives the
        // session, the CLIENT VM is torn down on leaving a map.
        *reinterpret_cast<void**>(static_cast<char*>(keyString) + 0x18) = shared;
        ++*reinterpret_cast<std::uint32_t*>(static_cast<char*>(keyString) + 8);
        const std::uint64_t key[2] = {0x8000010, reinterpret_cast<std::uintptr_t>(keyString)};
        const std::uint64_t value[2] = {0x5000002, static_cast<std::uint64_t>(entry.value)};
        // 1 for a new slot, 0 when the key landed in an existing node - including
        // after a rehash, so 0 is not a failure (see TableStoreTop).
        const int result = insert(constants, key, value);
        LogFormat("[NorthstarPS4] runtime constant name=%s value=%lld result=%d\n", entry.name, static_cast<long long>(entry.value), result);
    }
    if (!RegisterRuntimeUiNatives(owner, context) || !InstallRuntimeUiCallbacks()) return false;
    return true;
}

#include "runtime_vm_lifecycle.inl"

bool BuildRuntimeManifest(void* self) noexcept {
    void* source = g_originalFsOpenEx(self, "scripts/vscripts/scripts.rson", "rb", 0, "GAME", nullptr);
    if (!source) return false;
    std::string original;
    char chunk[4096];
    int count = 0;
    do {
        count = g_originalFsRead(reinterpret_cast<char*>(self) + 8, chunk, sizeof(chunk), source);
        if (count > 0) original.append(chunk, count);
    } while (count == sizeof(chunk) && original.size() < 1024 * 1024);
    g_originalFsClose(reinterpret_cast<char*>(self) + 8, source);
    if (count < 0 || original.empty() || original.size() >= 1024 * 1024) return false;
    std::string initBlocks, modBlocks;
    static ModDiscovery discovery;
    CollectModNames(discovery);
    // Collected rather than appended directly, so a script path declared by
    // more than one mod is resolved instead of emitted twice. The engine treats
    // a repeat as fatal:
    //
    //   FatalError: Script "_custom_codecallbacks_client.gnut" is being loaded
    //               more than once from "scripts/vscripts/scripts.rson"
    //
    // which is exactly what an override looks like - Northstar.PS4 ships its
    // own copy of a script Northstar.Client also ships. The file overlay
    // already resolves that by walking mod roots backwards so the highest
    // LoadPriority wins; the manifest has to agree, or the overlay serves one
    // file while the manifest asks for it twice.
    //
    // `discovery` is ordered by ascending LoadPriority, so last-wins matches
    // both the overlay and PC's AddSearchPath semantics. The first occurrence
    // keeps its position, because scripts.rson order is load order and an
    // override should not reorder anything around it.
    //
    // One mod may list the same file more than once with different RunOn, e.g.
    // { "Path": "x.nut", "RunOn": "UI" } and { "Path": "x.nut", "RunOn":
    // "CLIENT" }. PC writes a block per entry, so those all stay; only another
    // mod's entry for the path overrides them.
    struct ManifestScript { std::string path, when; int mod; };
    std::vector<ManifestScript> scripts;
    for (int i = 0; i < discovery.count; ++i) {
        char metadataPath[kModDirCapacity + 16]{};
        std::snprintf(metadataPath, sizeof(metadataPath), "%s/mod.json", discovery.dirs[i]);
        static char json[kModJsonBufferSize];
        std::size_t size = 0;
        static ModInfo info;
        // Discovery already parsed it; if it cannot be read again, only this
        // mod's scripts are left out.
        if (!ReadFileIntoBuffer(metadataPath, json, sizeof(json), size) || !ParseModMetadata(json, info)) {
            LogFormat("[NorthstarPS4] manifest skipped mod with unreadable metadata: %s\n", metadataPath);
            continue;
        }
        if (info.initScript[0] && !g_runtimeVmInitHooked) {
            // The client and delayed server VM-init hooks compile every mod's
            // InitScript directly in all three contexts. Keep the manifest
            // fallback only when that runtime lifecycle is unavailable;
            // otherwise the second compile is a fatal type redefinition.
            initBlocks += "When: \"SERVER || CLIENT || UI\"\nScripts:\n[\n";
            initBlocks += info.initScript;
            initBlocks += "\n]\n";
        }
        const char* entries = JsonFindMember(json, "Scripts");
        if (!entries || *JsonSkipWs(entries) != '[') continue;
        entries = JsonSkipWs(entries + 1);
        while (*entries && *entries != ']') {
            const char* pathValue = JsonFindMember(entries, "Path");
            const char* whenValue = JsonFindMember(entries, "RunOn");
            char path[256]{}, when[512]{}, normalized[256]{};
            // As PC's Mod::ParseScripts, an entry without a Path or RunOn is
            // skipped with a warning; it must not cost every mod its scripts.
            // A quote, newline or bracket would break the generated rson, so
            // such an entry is skipped too.
            if (!pathValue || !JsonExtractString(pathValue, path, sizeof(path)) ||
                !whenValue || !JsonExtractString(whenValue, when, sizeof(when)) ||
                !NormalizeRequestedPath(path[0] == '/' ? path + 1 : path, normalized, sizeof(normalized)) ||
                std::strpbrk(when, "\"\r\n") || std::strpbrk(path, "\"\r\n[]")) {
                LogFormat("[NorthstarPS4] manifest skipped invalid script entry mod=%s script=%s\n", info.name, path);
            } else {
                auto existing = scripts.end();
                for (auto it = scripts.begin(); it != scripts.end(); ++it)
                    if (it->path == normalized) { existing = it; break; }
                if (existing == scripts.end()) {
                    scripts.push_back({normalized, when, i});
                } else if (existing->mod == i) {
                    auto last = existing;
                    for (auto it = existing; it != scripts.end(); ++it)
                        if (it->path == normalized) last = it;
                    scripts.insert(last + 1, {normalized, when, i});
                } else {
                    LogFormat("[NorthstarPS4] manifest override mod=%s script=%s\n", info.name, normalized);
                    existing->when = when;
                    existing->mod = i;
                    const std::string key = normalized;
                    for (auto it = existing + 1; it != scripts.end();)
                        it = it->path == key ? scripts.erase(it) : it + 1;
                }
            }
            entries = JsonSkipWs(JsonSkipValue(entries));
            if (*entries != ',') break;
            entries = JsonSkipWs(entries + 1);
        }
    }
    for (const auto& script : scripts) {
        modBlocks += "When: \"";
        modBlocks += script.when;
        modBlocks += "\"\nScripts:\n[\n";
        modBlocks += script.path;
        modBlocks += "\n]\n";
    }
    const int scriptCount = static_cast<int>(scripts.size());
    // Runtime compiled cache, like PC Northstar. Retail archives and mod sources
    // are only read. Init declarations precede scripts that reference their types.
    mkdir("/data/northstar_ps4", 0777);
    FILE* output = std::fopen(kRuntimeRson, "wb");
    if (!output) { LogFormat("[NorthstarPS4] runtime manifest cache is not writable\n"); return false; }
    const std::string combined = initBlocks + "\n" + original + "\n" + modBlocks;
    bool ok = std::fwrite(combined.data(), 1, combined.size(), output) == combined.size();
    if (std::fclose(output) != 0) ok = false;
    LogFormat("[NorthstarPS4] runtime manifest generated mods=%d scripts=%d bytes=%zu success=%d\n", discovery.count, scriptCount, combined.size(), ok ? 1 : 0);
    return ok;
}

#include "runtime_keyvalues.inl"
#include "runtime_particles.inl"
#include "runtime_pdef.inl"

// IBaseFileSystem::Size(fileName, pathID), primary vtable slot 135. A patched
// file must report the length of the merged copy that Open will hand back, or
// the engine allocates for the original and truncates the rest.
std::uint64_t ModSize(void* self, const char* fileName, const char* pathID) noexcept {
    char normalized[256]{};
    const char* patched = nullptr;
    NormalizeRequestedPath(fileName, normalized, sizeof(normalized));
    if (RuntimePdefPath(normalized)) {
        std::uint64_t size = 0;
        if (RuntimePdefSize(size)) return size;
        return 0;
    }
    if (ParticleManifestPath(normalized)) {
        std::uint64_t size = 0;
        if (ParticleManifestSize(self, size)) return size;
    }
    if (kKeyValuesMergeEnabled && normalized[0] &&
        (patched = CanonicalKeyValuePath(normalized)) != nullptr) {
        std::uint64_t size = 0;
        if (KeyValuesServedSize(self, patched, size)) {
            LogFormat("[NorthstarPS4] keyvalues size %s = %llu\n",
                normalized, static_cast<unsigned long long>(size));
            return size;
        }
    }
    return g_originalFsSize(self, fileName, pathID);
}

// IBaseFileSystem is exposed at fs+8 as a secondary interface. Its Size thunk
// adjusts `this` by -8 and jumps directly to the implementation at 0xde20;
// it does not dispatch through primary slot 135. Most KeyValues callers use
// this interface, so hook its slot as well or they still allocate for the
// retail file and read a larger generated merge short.
std::uint64_t ModSecondarySize(void* self, const char* fileName, const char* pathID) noexcept {
    return ModSize(reinterpret_cast<char*>(self) - 8, fileName, pathID);
}

#include "runtime_vpks.inl"
#include "runtime_rpaks.inl"
#include "runtime_mod_reload.inl"
// After runtime_vpks.inl: the map command guard checks mod map archives.
#include "runtime_concommands.inl"
#include "runtime_chat_client.inl"
#include "runtime_audio.inl"
// After runtime_mod_reload.inl and WriteEngineCode (runtime_concommands.inl).
#include "runtime_localise_boot.inl"
#include "runtime_server_vm.inl"
#include "runtime_mod_concommands.inl"
#include "runtime_http.inl"
#include "runtime_http_script.inl"
#include "runtime_host_frame.inl"
// After the HTTP transport (the Atlas template) and runtime_concommands.inl.
#include "runtime_bans.inl"
#include "runtime_string_commands.inl"
#include "runtime_atlas_server.inl"
#include "runtime_netmessage_fixes.inl"
#include "runtime_materials.inl"
#include "runtime_script_errors.inl"
#include "runtime_signin.inl"

// IBaseFileSystem::ReadFile - secondary slot 14, filesystem_stdio+0xc3d0.
//
// Some loaders read a whole file in one call instead of opening it, and
// ReadFile opens internally without going through OpenEx, so none of the mod
// overlay above applies to it. That is how the server's per-level AI init
// loads its behaviour definitions (server.prx 0x2fc2c4:
// `call [rax+0x70]` on fs+8 with pathID "game"), and it is why hosting a
// match died on
//
//   FatalError: Couldn't read scripts/aibehavior/behaviors.txt!
//
// even though Northstar.CustomServers ships that file: the stock game keeps it
// only in the single-player archives, on PS4 and PC alike, and PC hosts serve
// it from the mod.
//
// Mod roots are tried in priority order, as OpenEx does; a hit is read by
// handing ReadFile the absolute mod path. Files OpenEx rewrites rather than
// overlays (the runtime scripts.rson, the generated pdef, KeyValues merges)
// keep ReadFile's stock behaviour, which is what they had before this hook
// existed, and are logged so a loader that reads them this way is noticed.
using FsReadFileFn = bool (*)(void*, const char*, const char*, void*, int, int, void*);
FsReadFileFn g_originalFsReadFile = nullptr;
constexpr std::size_t kSecondaryFsTableSlots = 64;
std::uintptr_t g_secondaryFsTable[kSecondaryFsTableSlots + 2]{};

bool PathIdIsGame(const char* pathID) noexcept {
    if (!pathID) return true;
    const char* game = "game";
    for (; *pathID && *game; ++pathID, ++game)
        if ((*pathID | 0x20) != *game) return false;
    return *pathID == '\0' && *game == '\0';
}

bool RewrittenByOpenEx(const char* normalized) noexcept {
    if (!std::strcmp(normalized, "scripts/vscripts/scripts.rson")) return true;
    if (RuntimePdefPath(normalized)) return true;
    if (ParticleManifestPath(normalized)) return true;
    if (kKeyValuesMergeEnabled && IsKeyValuePatched(normalized)) return true;
    return false;
}

bool ModReadFile(void* self, const char* fileName, const char* pathID, void* buffer,
    int maxBytes, int startingByte, void* alloc) noexcept {
    char normalized[256]{};
    if (PathIdIsGame(pathID) && NormalizeRequestedPath(fileName, normalized, sizeof(normalized))) {
        if (RuntimePdefPath(normalized)) {
            if (RuntimePdefReady() && g_originalFsReadFile(self, kRuntimePdefOutput, pathID,
                    buffer, maxBytes, startingByte, alloc)) {
                LogFormat("[NorthstarPS4] generated pdef read: %s\n", kRuntimePdefOutput);
                return true;
            }
            LogFormat("[NorthstarPS4] generated pdef ReadFile refused\n");
            return false;
        }
        if (ParticleManifestPath(normalized) && ParticleManifestReady(self)) {
            if (g_originalFsReadFile(self, kParticleManifestOutput, pathID, buffer,
                    maxBytes, startingByte, alloc)) {
                LogFormat("[NorthstarPS4] particles manifest read: %s\n", kParticleManifestOutput);
                return true;
            }
        }
        if (RewrittenByOpenEx(normalized)) {
            LogFormat("[NorthstarPS4] ReadFile of rewritten file left stock: %s\n", normalized);
        } else {
            char candidate[384];
            if (ResolveModFile(normalized, candidate, sizeof(candidate))) {
                if (g_originalFsReadFile(self, candidate, pathID, buffer, maxBytes, startingByte, alloc)) {
                    LogFormat("[NorthstarPS4] mod file read: %s\n", candidate);
                    return true;
                }
                LogFormat("[NorthstarPS4] mod file read failed, using stock: %s\n", candidate);
            }
        }
    }
    return g_originalFsReadFile(self, fileName, pathID, buffer, maxBytes, startingByte, alloc);
}

void* ModOpenEx(void* self, const char* fileName, const char* mode,
    std::uint32_t flags, const char* pathID, char** resolved) noexcept {
    // server.prx arrives mid-map-load; this is the earliest hot path that sees it.
    TryInstallServerVm();
    // Catch preload archives when the engine mounted its initial stock set
    // before our interface hook was installed. Run on the engine reader thread.
    if (fileName && std::strstr(fileName, "scripts/vscripts/scripts.rson"))
        MountModVpks(self, nullptr, nullptr);
    const bool readOnly = mode && std::strchr(mode, 'r') &&
        !std::strchr(mode, '+') && !std::strchr(mode, 'w') && !std::strchr(mode, 'a');
    char normalized[256]{};
    const bool trace = fileName && (std::strstr(fileName, "scripts.rson") ||
        std::strstr(fileName, "_menus.nut") || std::strstr(fileName, "panel_mainmenu.nut"));
    if (trace) LogFormat("[NorthstarPS4] OpenEx requested=%s pathID=%s\n", fileName, pathID ? pathID : "(null)");
    if (readOnly && NormalizeRequestedPath(fileName, normalized, sizeof(normalized)) &&
        RuntimePdefPath(normalized)) {
        if (!RuntimePdefReady()) {
            LogFormat("[NorthstarPS4] generated pdef open refused\n");
            return nullptr;
        }
        void* handle = g_originalFsOpenEx(self, kRuntimePdefOutput, mode, flags, pathID, resolved);
        LogFormat("[NorthstarPS4] generated pdef served handle=%p\n", handle);
        return handle;
    }
    if (readOnly && NormalizeRequestedPath(fileName, normalized, sizeof(normalized)) &&
        std::strcmp(normalized, "scripts/vscripts/scripts.rson") == 0) {
        if (!g_runtimeManifestGenerated) g_runtimeManifestGenerated = BuildRuntimeManifest(self);
        if (g_runtimeManifestGenerated) {
            void* handle = g_originalFsOpenEx(self, kRuntimeRson, mode, flags, pathID, resolved);
            LogFormat("[NorthstarPS4] runtime manifest served handle=%p\n", handle);
            if (handle) return handle;
        }
    }
    if (readOnly && NormalizeRequestedPath(fileName, normalized, sizeof(normalized)) &&
        ParticleManifestPath(normalized) && ParticleManifestReady(self)) {
        void* handle = g_originalFsOpenEx(self, kParticleManifestOutput, mode, flags, pathID, resolved);
        if (handle) {
            LogFormat("[NorthstarPS4] particles manifest served\n");
            return handle;
        }
    }
    // KeyValues patches. A patched file is merged on its first request and the
    // single complete result is served in its place; later requests reuse it.
    // If the merge fails for any reason this falls through to the stock file,
    // so a bad patch degrades to vanilla rather than failing to boot.
    const char* patched = nullptr;
    if (kKeyValuesMergeEnabled && readOnly &&
        NormalizeRequestedPath(fileName, normalized, sizeof(normalized)) &&
        (patched = CanonicalKeyValuePath(normalized)) != nullptr &&
        (KeyValuesAlreadyBuilt(patched) || BuildKeyValuesPatch(self, patched))) {
        char candidate[512];
        if (KeyValuesOutputPath(patched, candidate, sizeof(candidate))) {
            void* handle = g_originalFsOpenEx(self, candidate, mode, flags, pathID, resolved);
            if (handle) {
                LogFormat("[NorthstarPS4] keyvalues served: %s\n", normalized);
                return handle;
            }
            LogFormat("[NorthstarPS4] keyvalues merged file would not open: %s\n", candidate);
        }
    }
    if (readOnly && (!pathID || std::strcmp(pathID, "GAME") == 0) &&
        NormalizeRequestedPath(fileName, normalized, sizeof(normalized))) {
        char candidate[384];
        if (ResolveModFile(normalized, candidate, sizeof(candidate))) {
            void* handle = g_originalFsOpenEx(self, candidate, mode, flags, pathID, resolved);
            if (handle) {
                LogFormat("[NorthstarPS4] mod file served: %s\n", candidate);
                return handle;
            }
        }
    }
    return g_originalFsOpenEx(self, fileName, mode, flags, pathID, resolved);
}

} // namespace

void ProbeFilesystemInterface(OrbisKernelModule fsHandle) noexcept {
    if (g_fsHookInstalled) return;
    using CreateInterfaceFn = void* (*)(const char*, int*);

    void* createInterfaceAddress = nullptr;
    const int dlsymResult =
        sceKernelDlsym(static_cast<std::int32_t>(fsHandle), "CreateInterface",
            &createInterfaceAddress);
    LogFormat("[NorthstarPS4] fs overlay dlsymResult=0x%x CreateInterface=%p fsHandle=0x%x\n",
        dlsymResult, createInterfaceAddress, fsHandle);
    if (dlsymResult != 0 || createInterfaceAddress == nullptr) return;

    auto createInterface = reinterpret_cast<CreateInterfaceFn>(createInterfaceAddress);
    int interfaceResult = -1;
    void* const fs = createInterface("VFileSystem017", &interfaceResult);
    LogFormat("[NorthstarPS4] fs overlay interface=%p result=%d\n",
        fs, interfaceResult);
    if (fs == nullptr) return;

    auto vtable = *reinterpret_cast<void***>(fs);
    auto vtable2 = *reinterpret_cast<void***>(
        reinterpret_cast<std::uintptr_t>(fs) + 8);
    if (vtable == nullptr || vtable2 == nullptr) {
        LogFormat("[NorthstarPS4] fs overlay invalid vtable=%p vtable2=%p\n",
            vtable, vtable2);
        return;
    }
    LogFormat("[NorthstarPS4] fs overlay vtable=%p vtable2=%p\n", vtable, vtable2);
    for (std::int32_t slot = 0; slot < 17; ++slot) {
        LogFormat("[NorthstarPS4] fs overlay vtable[%d]=%p\n",
            slot, vtable[slot]);
    }
    // All of IBaseFileSystem, Read (0) through UnzipFile (16). Slot 14 is
    // ReadFile, hooked below.
    for (std::int32_t slot = 0; slot < 17; ++slot) {
        LogFormat("[NorthstarPS4] fs overlay vtable2[%d]=%p\n",
            slot, vtable2[slot]);
    }
    void* const fsFieldAddr =
        reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fs) + 8);
    auto originalOpen = reinterpret_cast<FsOpenFn>(vtable2[2]);
    auto originalRead = reinterpret_cast<FsReadFn>(vtable2[0]);
    auto originalClose = reinterpret_cast<FsCloseFn>(vtable2[3]);
    LogFormat("[NorthstarPS4] fs overlay vtable2[0]=%p vtable2[2]=%p vtable2[3]=%p vtable2[10]=%p\n",
        vtable2[0], vtable2[2], vtable2[3], vtable2[10]);

    // Discover mods and install the mod search-path overlay (only when at
    // least one mod root exists; otherwise the game's open dispatch is left
    // untouched).
    ModOverlay* overlay = BuildModOverlay();
    if (overlay->roots.empty()) { delete overlay; return; }
    g_modOverlay.store(overlay, std::memory_order_release);
    OrbisKernelModuleInfo fsInfo{};
    fsInfo.size = sizeof(fsInfo);
    if (sceKernelGetModuleInfo(fsHandle, &fsInfo) != 0 || fsInfo.segmentCount == 0) return;
    const auto base = reinterpret_cast<std::uintptr_t>(fsInfo.segmentInfo[0].address);
    // filesystem_stdio.prx SHA256 4d6b7b653c1d9cde01b2f0634d11a06d8b986dded4374b87ca330100e4969266.
    // Read-only disassembly: secondary Open at d480 adjusts this by -8 and
    // jumps through primary slot 0x260/8 (76), OpenEx at d4a0.
    constexpr std::uint8_t openExPreimage[] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x81,0xec,0x58,0x02,0x00,0x00};
    constexpr std::uint8_t cachePreimage[] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x53,0x48,0x81,0xec,0x28,0x02,0x00,0x00};
    // Size(fileName, pathID): secondary slot 7 is a `this -= 8` thunk straight
    // into this implementation. Because it is a direct jump rather than a
    // virtual dispatch, both interface slots must be replaced.
    constexpr std::uint8_t sizePreimage[] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x81,0xec,0xa8,0x01,0x00,0x00};
    const bool matches = reinterpret_cast<std::uintptr_t>(vtable) == base + 0x70eb0 &&
        reinterpret_cast<std::uintptr_t>(vtable2) == base + 0x713f0 &&
        reinterpret_cast<std::uintptr_t>(vtable[135]) == base + 0xde20 &&
        ValidateEnginePreimage(base, fsInfo.segmentInfo[0].size, 0xde20, sizePreimage, sizeof(sizePreimage)) &&
        reinterpret_cast<std::uintptr_t>(vtable[76]) == base + 0xd4a0 &&
        reinterpret_cast<std::uintptr_t>(vtable[97]) == base + 0x67f0 &&
        ValidateEnginePreimage(base, fsInfo.segmentInfo[0].size, 0x67f0, cachePreimage, sizeof(cachePreimage)) &&
        reinterpret_cast<std::uintptr_t>(vtable2[2]) == base + 0xd480 &&
        ValidateEnginePreimage(base, fsInfo.segmentInfo[0].size, 0xd4a0, openExPreimage, sizeof(openExPreimage));
    LogFormat("[NorthstarPS4] OpenEx profile gate base=%p match=%d\n", reinterpret_cast<void*>(base), matches ? 1 : 0);
    if (!matches) return;
    g_originalFsOpen = originalOpen;
    g_originalFsOpenEx = reinterpret_cast<FsOpenExFn>(vtable[76]);
    g_fsInstance = fs;
    g_originalFsRead = originalRead;
    g_originalFsClose = originalClose;
    // Include the offset-to-top and RTTI entries preceding the vtable.
    for (std::int32_t i = -2; i < 166; ++i)
        g_primaryFsTable[i + 2] = reinterpret_cast<std::uintptr_t>(vtable[i]);
    g_primaryFsTable[78] = reinterpret_cast<std::uintptr_t>(&ModOpenEx);
    g_originalFsSize = reinterpret_cast<FsSizeFn>(vtable[135]);
    g_primaryFsTable[137] = reinterpret_cast<std::uintptr_t>(&ModSize);
    g_originalFsReadCache = reinterpret_cast<FsReadCacheFn>(vtable[97]);
    g_primaryFsTable[99] = reinterpret_cast<std::uintptr_t>(&ModReadFromCache);
    constexpr std::uint8_t mountBytes[] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x81,0xec,0x28,0x02,0x00,0x00};
    if (reinterpret_cast<std::uintptr_t>(vtable[113]) == base + 0xa900 &&
        ValidateEnginePreimage(base, fsInfo.segmentInfo[0].size, 0xa900, mountBytes, sizeof(mountBytes))) {
        DiscoverModVpks();
        g_originalMountVpk = reinterpret_cast<FsMountVpkFn>(vtable[113]);
        g_primaryFsTable[115] = reinterpret_cast<std::uintptr_t>(&ModMountVpk);
        g_modVpkHookReady = true;
        LogFormat("[NorthstarPS4] MountVPK hook installed archives=%zu\n", g_modVpks.size());
    } else LogFormat("[NorthstarPS4] MountVPK profile mismatch; mod VPK mounting disabled\n");
    *reinterpret_cast<void**>(fs) = g_primaryFsTable + 2;
    // Size callers and ReadFile live on the secondary table (fs+8). Gate each
    // replacement independently; an unknown entry remains stock while the
    // other hook and everything above stay in place.
    constexpr std::uint8_t secondarySizePreimage[] = {0x48,0x83,0xc7,0xf8,0xe9,0x37,0xfc,0xff,0xff};
    constexpr std::uint8_t readFilePreimage[] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x83,0xec,0x18,0x49,0x89,0xcf,0x48,0x89,0xfb,0x4c,0x89,0x4d,0xc8,0x49,0x89,0xd1,0x49,0x89};
    const bool secondarySizeMatches =
        reinterpret_cast<std::uintptr_t>(vtable2[7]) == base + 0xe1e0 &&
        ValidateEnginePreimage(base, fsInfo.segmentInfo[0].size, 0xe1e0,
            secondarySizePreimage, sizeof(secondarySizePreimage));
    const bool readFileMatches =
        reinterpret_cast<std::uintptr_t>(vtable2[14]) == base + 0xc3d0 &&
        ValidateEnginePreimage(base, fsInfo.segmentInfo[0].size, 0xc3d0,
            readFilePreimage, sizeof(readFilePreimage));
    if (secondarySizeMatches || readFileMatches) {
        // Offset-to-top and RTTI come across with the table, as for the primary.
        for (std::size_t i = 0; i < kSecondaryFsTableSlots + 2; ++i)
            g_secondaryFsTable[i] = reinterpret_cast<std::uintptr_t>(vtable2[static_cast<std::ptrdiff_t>(i) - 2]);
        if (secondarySizeMatches) {
            g_secondaryFsTable[7 + 2] = reinterpret_cast<std::uintptr_t>(&ModSecondarySize);
            LogFormat("[NorthstarPS4] secondary Size hook installed\n");
        } else {
            LogFormat("[NorthstarPS4] secondary Size profile mismatch; generated files may be read short\n");
        }
        if (readFileMatches) {
            g_originalFsReadFile = reinterpret_cast<FsReadFileFn>(vtable2[14]);
            g_secondaryFsTable[14 + 2] = reinterpret_cast<std::uintptr_t>(&ModReadFile);
            LogFormat("[NorthstarPS4] ReadFile hook installed\n");
        } else {
            LogFormat("[NorthstarPS4] ReadFile profile mismatch; whole-file reads bypass mods\n");
        }
        *reinterpret_cast<void**>(reinterpret_cast<std::uintptr_t>(fs) + 8) = g_secondaryFsTable + 2;
    } else {
        LogFormat("[NorthstarPS4] secondary Size profile mismatch; generated files may be read short\n");
        LogFormat("[NorthstarPS4] ReadFile profile mismatch; whole-file reads bypass mods\n");
    }
    g_fsHookInstalled = true;
    LogFormat("[NorthstarPS4] OpenEx hook installed roots=%d\n", ModRootCount());
    CollectKeyValuePatches();

    // Probe through the repointed (hooked) interface so results reflect mod
    // search-path resolution instead of the pre-hook function pointer.
    auto activeVtable2 = *reinterpret_cast<void***>(
        reinterpret_cast<std::uintptr_t>(fs) + 8);
    auto open = reinterpret_cast<FsOpenFn>(activeVtable2[2]);
    auto tryOpen = [&](const char* tag, const char* fileName) {
        void* const handle = open(fsFieldAddr, fileName, "rb", "GAME", 0);
        if (handle == nullptr) {
            LogFormat("[NorthstarPS4] fs overlay open %-12s %-40s failed\n",
                tag, fileName);
            return;
        }
        char buffer[80]{};
        const std::int32_t bytesRead =
            originalRead(fsFieldAddr, buffer, sizeof(buffer) - 1, handle);
        buffer[sizeof(buffer) - 1] = '\0';
        LogFormat("[NorthstarPS4] fs overlay open %-12s %-40s handle=%p read=%d bytes=%.*s\n",
            tag, fileName, handle, bytesRead,
            bytesRead > 0 ? bytesRead : 0, buffer);
        originalClose(fsFieldAddr, handle);
    };

    const struct { const char* tag; const char* file; } probePaths[] = {
        { "client-init", "scripts/vscripts/cl_northstar_client_init.nut" },
        { "client-loc-eng",
            "resource/northstar_client_localisation_english.txt" },
        { "client-cfg", "cfg/autoexec_ns_client.cfg" },
        { "custom-nut", "scripts/vscripts/_disallowed_tacticals.gnut" },
        { "base-ui-menus", "scripts/vscripts/ui/_menus.nut" },
        { "abs-init",
            "/app0/R2Northstar/mods/Northstar.Client/mod/scripts/vscripts/cl_northstar_client_init.nut" },
    };
    for (const auto& probe : probePaths) {
        tryOpen(probe.tag, probe.file);
    }
}
// Loads each mod's Localisation[] array through the game's native localise
// interface (CLocalise::AddFile) so mod tokens resolve exactly like base game
// localisation instead of depending on the VPK bake. Mirrors the PC hook in
// modlocalisation.cpp: AddFile(instance, path, nullptr, false), where path
// keeps the %language% token and the game substitutes the current language.
void ProbeLocaliseInterface(OrbisKernelModule localizeHandle,
    std::uintptr_t localizeBase, std::size_t localizeSize) noexcept {
    using AddFileFn = bool (*)(void*, const char*, const char*, bool);
    LogFormat("[NorthstarPS4] localise probe start handle=0x%x base=%p size=0x%zx\n",
        localizeHandle, reinterpret_cast<void*>(localizeBase), localizeSize);

    const bool addFileMatches = ValidateEnginePreimage(localizeBase,
        localizeSize, kLocalizeAddFileVa, kLocalizeAddFilePreimage,
        sizeof(kLocalizeAddFilePreimage));
    const bool accessorMatches = ValidateEnginePreimage(localizeBase,
        localizeSize, kLocalizeAccessorVa, kLocalizeAccessorPreimage,
        sizeof(kLocalizeAccessorPreimage));
    LogFormat("[NorthstarPS4] localise gate addFile=%d accessor=%d\n",
        addFileMatches ? 1 : 0, accessorMatches ? 1 : 0);
    if (!addFileMatches || !accessorMatches) {
        LogFormat("[NorthstarPS4] localise refused: profile preimage mismatch\n");
        return;
    }
    if (kLocalizeInstanceVa > localizeSize) {
        LogFormat("[NorthstarPS4] localise refused: instance VA out of range\n");
        return;
    }
    // The singleton object lives in .bss at localizeBase + kLocalizeInstanceVa;
    // its first qword is the vptr installed by the module's own init code and
    // points to the relocated vtable in the rodata segment. AddFile is reached
    // through vtable slot 9 (+0x48), which the loader relocates to a file VA
    // inside the module (observed to be AddFile itself, 0x5c60).
    const std::uintptr_t thisAddr = localizeBase + kLocalizeInstanceVa;
    const std::uintptr_t vptr = *reinterpret_cast<const std::uintptr_t*>(thisAddr);
    const bool vptrInModule = vptr >= localizeBase &&
        vptr - localizeBase < localizeSize;
    bool slotInModule = false;
    std::uintptr_t addFileSlot = 0;
    if (vptrInModule) {
        addFileSlot = *reinterpret_cast<const std::uintptr_t*>(vptr + 0x48);
        slotInModule = addFileSlot >= localizeBase &&
            addFileSlot - localizeBase < localizeSize;
        LogFormat("[NorthstarPS4] localise singleton this=%p vptr=%p vtable[9]=%p this+0x48=%u\n",
            reinterpret_cast<void*>(thisAddr), reinterpret_cast<void*>(vptr),
            reinterpret_cast<void*>(addFileSlot),
            *reinterpret_cast<const std::uint8_t*>(thisAddr + 0x48));
    }
    if (!vptrInModule || !slotInModule) {
        LogFormat("[NorthstarPS4] localise refused: vtable chain invalid vptrInModule=%d slotInModule=%d\n",
            vptrInModule ? 1 : 0, slotInModule ? 1 : 0);
        return;
    }
    // The mods' files are added on the game's thread (runtime_localise_boot.inl):
    // calling AddFile from this thread raced the engine's own localisation
    // loading and hung boots. Publishing the validated AddFile lets the first
    // host frame add them if the engine hook was refused.
    if (!g_localiseAddFile) {
        g_localiseThis = thisAddr;
        g_localiseAddFile = reinterpret_cast<AddFileFn>(addFileSlot);
    }
    LogFormat("[NorthstarPS4] localise probe complete engineLocalizeMatches=%d\n",
        BootLocalizeIs(thisAddr) ? 1 : 0);
}
void* ModuleTracker(void*) noexcept {

    bool engineSeen = false;
    bool clientSeen = false;
    std::size_t previousAvailable = static_cast<std::size_t>(-1);
    bool loggedHandles[kMaxModules]{};
    OrbisKernelModule vstdlibHandle = static_cast<OrbisKernelModule>(-1);
    OrbisKernelModule engineHandle = static_cast<OrbisKernelModule>(-1);
    OrbisKernelModule fsHandle = static_cast<OrbisKernelModule>(-1);
    OrbisKernelModule rtechHandle = static_cast<OrbisKernelModule>(-1);
    OrbisKernelModule localizeHandle = static_cast<OrbisKernelModule>(-1);
    std::uintptr_t localizeBase = 0;
    std::size_t localizeSize = 0;
    std::uintptr_t engineBase = 0;
    std::uintptr_t clientBase = 0;
    std::size_t clientSpan = 0;
    std::size_t engineSize = 0;
    for (std::uint32_t attempt = 0; attempt < 600 && !(engineSeen && clientSeen); ++attempt) {
        OrbisKernelModule handles[kMaxModules]{};
        std::size_t available = 0;
        const int listResult = sceKernelGetModuleList(handles, sizeof(handles), &available);
        if (attempt == 0 || available != previousAvailable) {
            LogFormat("[NorthstarPS4] module scan attempt=%u result=0x%x available=%zu\n",
                attempt, listResult, available);
            previousAvailable = available;
        }
        if (listResult == 0) {
            const std::size_t count = available < kMaxModules ? available : kMaxModules;
            for (std::size_t i = 0; i < count; ++i) {
                OrbisKernelModuleInfo info{};
                info.size = sizeof(info);
                const int infoResult = sceKernelGetModuleInfo(handles[i], &info);
                if (attempt == 0) {
                    LogFormat("[NorthstarPS4] initial[%zu] handle=0x%x infoResult=0x%x name=%s segments=%u\n",
                        i, handles[i], infoResult, infoResult == 0 ? info.name : "<unavailable>",
                        infoResult == 0 ? info.segmentCount : 0);
                    if (infoResult == 0) {
                        const std::uint32_t initialSegments =
                            info.segmentCount < 4 ? info.segmentCount : 4;
                        for (std::uint32_t segment = 0; segment < initialSegments; ++segment) {
                            LogFormat("[NorthstarPS4]   initial[%zu].segment[%u] address=%p size=0x%x prot=0x%x\n",
                                i, segment, info.segmentInfo[segment].address,
                                info.segmentInfo[segment].size, info.segmentInfo[segment].prot);
                        }
                    }
                }
                if (infoResult == 0 && handles[i] < kMaxModules && !loggedHandles[handles[i]]) {
                    loggedHandles[handles[i]] = true;
                    LogFormat("[NorthstarPS4] discovered module=%s handle=0x%x segments=%u\n",
                        info.name, handles[i], info.segmentCount);
                }
                if (infoResult == 0 && ModuleNamed(info.name, "vstdlib")) {
                    vstdlibHandle = handles[i];
                }
                if (infoResult == 0 &&
                    std::strstr(info.name, "filesystem_stdio") != nullptr) {
                    fsHandle = handles[i];
                }
                if (infoResult == 0 && std::strstr(info.name, "rtech_game") != nullptr) {
                    rtechHandle = handles[i];
                }
                if (infoResult == 0 && std::strstr(info.name, "materialsystem") != nullptr && info.segmentCount > 0) {
                    InstallLooseMaterialFallback(reinterpret_cast<std::uintptr_t>(info.segmentInfo[0].address));
                    InstallLooseTextureOverride(reinterpret_cast<std::uintptr_t>(info.segmentInfo[0].address));
                }
                if (infoResult == 0 && std::strstr(info.name, "localize") != nullptr) {
                    localizeHandle = handles[i];
                    if (info.segmentCount > 0) {
                        localizeBase = reinterpret_cast<std::uintptr_t>(
                            info.segmentInfo[0].address);
                        for (std::uint32_t segment = 0;
                            segment < info.segmentCount && segment < 4; ++segment) {
                            const auto segmentAddress = reinterpret_cast<std::uintptr_t>(
                                info.segmentInfo[segment].address);
                            const auto segmentEnd =
                                segmentAddress + info.segmentInfo[segment].size;
                            if (segmentEnd > localizeBase &&
                                segmentEnd - localizeBase > localizeSize) {
                                localizeSize = segmentEnd - localizeBase;
                            }
                        }
                    }
                }
                if (infoResult != 0 || !IsTarget(info.name)) continue;
                const bool isEngine = std::strstr(info.name, "engine.prx") != nullptr ||
                    std::strstr(info.name, "engine.sprx") != nullptr;
                const bool isClient = std::strstr(info.name, "client.prx") != nullptr ||
                    std::strstr(info.name, "client.sprx") != nullptr;
                if (isEngine) {
                    engineHandle = handles[i];
                    if (info.segmentCount > 0) {
                        engineBase = reinterpret_cast<std::uintptr_t>(info.segmentInfo[0].address);
                        engineSize = info.segmentInfo[0].size;
                        // Before the engine reaches vgui init, if possible.
                        InstallBootLocalisation(engineBase, engineSize);
                    }
                }
                if (isClient && info.segmentCount > 0) {
                    clientBase = reinterpret_cast<std::uintptr_t>(info.segmentInfo[0].address);
                    for (std::uint32_t segment = 0; segment < info.segmentCount && segment < 4; ++segment) {
                        const auto segmentAddress =
                            reinterpret_cast<std::uintptr_t>(info.segmentInfo[segment].address);
                        const auto segmentEnd = segmentAddress + info.segmentInfo[segment].size;
                        if (segmentEnd > clientBase && segmentEnd - clientBase > clientSpan) {
                            clientSpan = segmentEnd - clientBase;
                        }
                    }
                }
                if ((isEngine && engineSeen) || (isClient && clientSeen)) continue;
                LogModule(handles[i], info);
                engineSeen = engineSeen || isEngine;
                clientSeen = clientSeen || isClient;
            }
        } else if (attempt == 0) {
            LogFormat(
                "[NorthstarPS4] sceKernelGetModuleList failed: 0x%x\n", listResult);
        }
        if (!(engineSeen && clientSeen)) sceKernelUsleep(100000);
    }
    g_runtimeClientBase = clientBase;
    g_runtimeClientSpan = clientSpan;
    InstallRuntimeVmInit();
    InstallRuntimeHostFrame(engineBase, engineSize);
    InstallClientChat(clientBase, clientSpan);
    InstallCustomAudio(clientBase, clientSpan);
    // Before the UI VM registers its natives.
    InstallClientUnsafeFuncStubs(clientBase);
    InstallRecoverableCompileErrors(clientBase);
    if (fsHandle != static_cast<OrbisKernelModule>(-1)) {
        ProbeFilesystemInterface(fsHandle);
    } else {
        LogFormat("[NorthstarPS4] fs overlay skipped: filesystem_stdio handle unavailable\n");
    }
    // After the filesystem overlay, so mod discovery has already run.
    if (rtechHandle != static_cast<OrbisKernelModule>(-1)) {
        InstallModRpakHook(rtechHandle);
    } else {
        LogFormat("[NorthstarPS4] mod rpak hook skipped: rtech_game handle unavailable\n");
    }
    if (vstdlibHandle != static_cast<OrbisKernelModule>(-1)) {
        ProbeCvarInterface(vstdlibHandle, engineBase, engineSize);
        StartPcSignIn();  // after the identity file is read
        // Now, while the game still has memory to spare: on a PS4 the SSL
        // and HTTP pools come out of it, and by the menus it is nearly gone.
        InitHttpTransport();
        RegisterNativeConCommands(engineBase, engineSize);
        if (engineHandle != static_cast<OrbisKernelModule>(-1)) {
        }
    } else {
        LogFormat("[NorthstarPS4] cvar probe skipped: vstdlib handle unavailable\n");
    }

    LogFormat(
        "[NorthstarPS4] module tracker complete engine=%d client=%d\n",
        engineSeen ? 1 : 0, clientSeen ? 1 : 0);
    LogFlexibleMemory("after hooking");
    if (localizeHandle != static_cast<OrbisKernelModule>(-1) && localizeBase != 0) {
        ProbeLocaliseInterface(localizeHandle, localizeBase, localizeSize);
    } else {
        LogFormat("[NorthstarPS4] localise probe skipped: localize module unavailable\n");
    }
    if (clientBase != 0) {
        ProbeUiVm(clientBase, clientSpan);
    }
    return nullptr;
}
} // namespace

bool Initialize(InitStage stage) noexcept {
    if (stage != InitStage::ModuleLoaded) return false;
    // musl (the OpenOrbis libc linked into this PRX) locks malloc only when
    // __libc.threads_minus_1 is non-zero, and only its own pthread_create
    // raises it. This module's threads come from scePthreadCreate and its hooks
    // run on the game's threads, so malloc ran unlocked from several threads at
    // once: boots crashed inside malloc or hung spinning on a corrupted free
    // list. OpenOrbis builds __wait as a bare return, so the lock
    // this turns on is a spinlock.
    if (g_muslLibc.threadsMinus1 == 0) g_muslLibc.threadsMinus1 = 1;
    // Before any thread of this module starts allocating (see heaparena).
    LogFlexibleMemory("before the heap arena");
    heaparena::Init();
    threadstacks::Init();
    LogFormat("[NorthstarPS4] heap arena %s (%zu MiB)\n", heaparena::g_base ? "mapped" : "unavailable; using mmap",
        heaparena::kArenaSize / (1024 * 1024));
    OrbisPthread thread{};
    const int result = StartRuntimeThread(&thread, ModuleTracker, nullptr, "NorthstarPS4");
    if (result != 0) {
        LogFormat("[NorthstarPS4] tracker thread creation failed: 0x%x\n", result);
        return false;
    }
    scePthreadDetach(thread);
    LogFormat("[NorthstarPS4] module tracker started\n");
    return true;
}

void Log(const char* message) noexcept {
    LogFormat("%s", message);
}
} // namespace northstar::ps4
