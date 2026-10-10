// The developer console (PC: the `~` key and `toggleconsole`).
//
// client.prx keeps Source's console. CGameConsole, the IGameConsole exported as
// GameConsole004, is a global at client+0x1e2ab88 (constructed at
// client+0x3c15c0) with its vtable at client+0xa362a0; m_bInitialized is at
// +8 and the CGameConsoleDialog at +0x10. The vtable follows Source's
// IGameConsole after the two destructors:
//
//   slot 2  Activate          client+0x3c1460
//   slot 3  Initialize        client+0x3c0f40  creates the dialog (0x398 bytes)
//   slot 4  Hide              client+0x3c14a0
//   slot 5  Clear             client+0x3c1530
//   slot 6  IsConsoleVisible  client+0x3c1580
//
// The PS4 game never calls Initialize, and the engine has no `toggleconsole`
// command (engine.prx only names it in its key-binding code), so the console
// is never shown. The natives below initialise it on first use and show or
// hide it. UI script runs on the main thread, where the menus' own panels are
// created.
//
// **Output.** The dialog's CConsolePanel installs its IConsoleDisplayFunc
// (panel+0x2a8, vtable client+0xa6c780) with ICvar::InstallConsoleDisplayFunc
// (VEngineCvar007 slot 25) in its constructor (client+0x5f5356), and
// vstdlib's ConsolePrintf (slot 28) hands each line to every installed display
// func. Nothing in the PS4 build prints there: the engine's console printing
// is compiled out (the `echo` callback, engine+0xf1290, is a bare `ret`). So
// the runtime feeds the console itself: script output (runtime_script_print.inl),
// typed commands and `echo` are kept in a ring of recent lines, and the host
// frame passes new lines to ConsolePrintf on the main thread, where the panel
// can be drawn into.
namespace gameconsole {

constexpr std::size_t kLineCount = 256;
constexpr std::size_t kLineLength = 256;
constexpr int kConsolePrintfSlot = 28;
// vstdlib's ConsolePrintf: the prologue, then `sub rsp, 0x20d8; mov r10, rsi`.
constexpr std::uint8_t kConsolePrintfPreimage[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
    0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xd8, 0x20, 0x00, 0x00, 0x49, 0x89, 0xf2};

using ConsolePrintfFn = void (*)(void*, const char*, ...);

// Zero-filled static storage; the counters only grow.
char g_lines[kLineCount][kLineLength];
std::uint64_t g_written = 0;
std::uint64_t g_shown = 0;
std::atomic_flag g_linesLock = ATOMIC_FLAG_INIT;
struct LinesLock {
    LinesLock() { while (g_linesLock.test_and_set(std::memory_order_acquire)) {} }
    ~LinesLock() { g_linesLock.clear(std::memory_order_release); }
};

// Adds a line for the console, from any thread. Long lines are cut.
void Write(const char* text) noexcept {
    if (!text) return;
    LinesLock lock;
    std::snprintf(g_lines[g_written % kLineCount], kLineLength, "%s", text);
    ++g_written;
}

ConsolePrintfFn Printer() noexcept {
    static ConsolePrintfFn printer = nullptr;
    static bool checked = false;
    if (checked) return printer;
    void* cvar = g_modConVarCvar;
    if (!cvar) return nullptr;
    checked = true;
    const auto address = (*reinterpret_cast<std::uintptr_t* const*>(cvar))[kConsolePrintfSlot];
    if (CodeReadable(address, sizeof(kConsolePrintfPreimage)) &&
        std::memcmp(reinterpret_cast<const void*>(address), kConsolePrintfPreimage, sizeof(kConsolePrintfPreimage)) == 0)
        printer = reinterpret_cast<ConsolePrintfFn>(address);
    else
        LogFormat("[NorthstarPS4] console output unavailable: vstdlib profile mismatch\n");
    return printer;
}

constexpr std::uintptr_t kObjectVa = 0x1e2ab88;
constexpr std::uintptr_t kVtableVa = 0xa362a0;
constexpr std::uintptr_t kActivateVa = 0x3c1460;
constexpr std::uintptr_t kInitializeVa = 0x3c0f40;
constexpr std::uintptr_t kHideVa = 0x3c14a0;
constexpr std::uintptr_t kClearVa = 0x3c1530;
constexpr std::uintptr_t kIsVisibleVa = 0x3c1580;

using ConsoleFn = void (*)(void*);
using ConsoleQueryFn = bool (*)(void*);

// The console object, if the module is the profiled build: its vtable pointer
// and every slot used here must hold the expected addresses.
void* Object() noexcept {
    const std::uintptr_t base = g_runtimeClientBase;
    if (!base) return nullptr;
    auto* object = reinterpret_cast<void*>(base + kObjectVa);
    const auto* vtable = *reinterpret_cast<const std::uintptr_t* const*>(object);
    static bool reported = false;
    const bool ok = reinterpret_cast<std::uintptr_t>(vtable) == base + kVtableVa &&
        vtable[2] == base + kActivateVa && vtable[3] == base + kInitializeVa &&
        vtable[4] == base + kHideVa && vtable[5] == base + kClearVa && vtable[6] == base + kIsVisibleVa;
    if (!ok && !reported) {
        reported = true;
        LogFormat("[NorthstarPS4] console unavailable: client profile mismatch\n");
    }
    return ok ? object : nullptr;
}

bool Initialized(void* object) noexcept {
    return *reinterpret_cast<const bool*>(static_cast<const char*>(object) + 8);
}

void Call(void* object, std::uintptr_t va) noexcept {
    reinterpret_cast<ConsoleFn>(g_runtimeClientBase + va)(object);
}

bool Open() noexcept {
    void* object = Object();
    if (!object) return false;
    if (!Initialized(object)) {
        Call(object, kInitializeVa);
        LogFormat("[NorthstarPS4] console initialised: dialog=%p\n",
            *reinterpret_cast<void**>(static_cast<char*>(object) + 0x10));
        if (!Initialized(object)) return false;
    }
    Call(object, kActivateVa);
    return true;
}

bool Visible() noexcept {
    void* object = Object();
    if (!object || !Initialized(object)) return false;
    return reinterpret_cast<ConsoleQueryFn>(g_runtimeClientBase + kIsVisibleVa)(object);
}

// Passes the lines written since the last call to the console. Main thread
// only (the host frame). Nothing is passed until the console exists; the
// first time, the ring's recent lines come through as its history.
void Flush() noexcept {
    if (g_shown == g_written) return;
    void* object = Object();
    if (!object || !Initialized(object)) return;
    const ConsolePrintfFn printer = Printer();
    if (!printer) return;
    char line[kLineLength];
    for (;;) {
        {
            LinesLock lock;
            if (g_shown + kLineCount < g_written) g_shown = g_written - kLineCount;
            if (g_shown == g_written) return;
            std::memcpy(line, g_lines[g_shown % kLineCount], kLineLength);
            ++g_shown;
        }
        printer(g_modConVarCvar, "%s\n", line);
    }
}

} // namespace gameconsole

namespace uiapi {

// NSPS4_OpenConsole(): shows the console, creating it the first time. False if
// this client build is not the profiled one.
int OpenConsole(void* vm) {
    Boolean(vm, gameconsole::Open());
    return 1;
}

// NSPS4_CloseConsole(): hides the console.
int CloseConsole(void* vm) {
    if (void* object = gameconsole::Object())
        if (gameconsole::Initialized(object)) gameconsole::Call(object, gameconsole::kHideVa);
    return 0;
}

// NSPS4_IsConsoleOpen()
int IsConsoleOpen(void* vm) {
    Boolean(vm, gameconsole::Visible());
    return 1;
}

} // namespace uiapi
