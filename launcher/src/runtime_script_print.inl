// Squirrel script output routed into the module log.
//
// The Squirrel base library registers `print` at VA 0x6d0b30 (its
// registration record is at 0xa83ea8, naming the string at 0x92ddc5), and that
// native ends in:
//
//   006d0b84  mov  rax, qword ptr [rbx + 0x50]    ; sqvm -> SQSharedState
//   006d0b88  mov  rcx, qword ptr [rax + 0x4350]  ; SQSharedState::_printfunc
//   006d0b8f  test rcx, rcx
//   006d0b92  je   0x6d0ba2                       ; null: returns silently
//   006d0b94  lea  rsi, [rip + ...]               ; "%s"
//   006d0ba0  call rcx                            ; printfunc(vm, "%s", text)
//
// The engine installs its own console sink there, which does not reach the
// log the way this module's sceKernelDebugOutText output does. The hook below
// tees rather than replaces: it logs the text and then forwards to whatever
// was installed, so the in-game console keeps working.
// Vanilla script funnels everything through that one native:
// `printl( text )` is `print( text + "\n" )`, `printt( ... )` joins its
// arguments and calls `printl`, and `Msg( text )` calls `print` directly.
//
// Installing a function pointer is a data write into the VM's own shared
// state, not a code patch, so no call site is rewritten and the engine's own
// `print` implementation still runs unchanged.
using ScriptPrintFn = void (*)(void*, const char*, ...);
constexpr std::size_t kSharedStatePrintFuncOffset = 0x4350;

// One entry per SQSharedState. UI and CLIENT have their own, and the label is
// captured at install time so the sink does not have to reach into the
// lifecycle globals to name the context.
//
// Every VM creation allocates a fresh shared state, so entries accumulate
// across map loads unless they are released. Entries are released on VM
// teardown (see RemoveScriptPrint, called from the destroy hook), and a full
// table evicts rather than refuses: a stale entry only ever refers to a shared
// state that has already been freed, and refusing would stop capturing script
// output for every later VM.
constexpr std::size_t kMaxScriptPrintHooks = 16;
struct ScriptPrintHook { void* shared; ScriptPrintFn original; const char* label; };
ScriptPrintHook g_scriptPrintHooks[kMaxScriptPrintHooks]{};
std::size_t g_scriptPrintHookCount = 0;

const ScriptPrintHook* FindScriptPrintHook(void* shared) noexcept {
    for (std::size_t i = 0; i < g_scriptPrintHookCount; ++i)
        if (g_scriptPrintHooks[i].shared == shared) return &g_scriptPrintHooks[i];
    return nullptr;
}

void NoteScriptOutput(const char* label, const char* text) noexcept;  // runtime_script_errors.inl
namespace gameconsole { void Write(const char* text) noexcept; }  // runtime_game_console.inl

void ScriptPrint(void* vm, const char* format, ...) noexcept {
    if (!format) return;
    char text[1024];
    va_list arguments;
    va_start(arguments, format);
    const int written = std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (written <= 0) return;
    // printl appends its own newline; LogFormat adds one too.
    std::size_t length = std::strlen(text);
    while (length && (text[length - 1] == '\n' || text[length - 1] == '\r')) text[--length] = '\0';
    const ScriptPrintHook* hook = vm
        ? FindScriptPrintHook(*reinterpret_cast<void**>(static_cast<char*>(vm) + 0x50))
        : nullptr;
    if (length) LogFormat("[NorthstarPS4] [%s script] %s\n", hook ? hook->label : "?", text);
    if (length && hook) NoteScriptOutput(hook->label, text);
    if (length) gameconsole::Write(text);
    // Preserve whatever the engine had installed, if anything ever is. The
    // original takes varargs, so the already-formatted text is passed through
    // the same "%s" shape the caller used.
    if (hook && hook->original) hook->original(vm, "%s", text);
}

// The sink itself is a data write into the VM's own SQSharedState, so it is
// module-independent; only the validation gate is not. server.prx carries its
// own copy of the same `print` native, so the caller says which module to
// validate against and the defaults keep every existing client call site
// unchanged. The server addresses were found by scanning for the 15-byte sink
// sequence, which occurs exactly once per module: client 0x6d0b84, server
// 0x691194, each sitting 0x54 bytes into its enclosing native.
bool InstallScriptPrint(void* shared, const char* label,
    std::uintptr_t base = 0, std::size_t span = 0,
    std::uintptr_t printVa = 0x6d0b30, std::uintptr_t sinkVa = 0x6d0b84) noexcept {
    if (base == 0) { base = g_runtimeClientBase; span = g_runtimeClientSpan; }
    if (!shared) return false;
    // This preimage encodes both offsets the sink depends on: `mov rax,[rbx+0x50]`
    // then `mov rcx,[rax+0x4350]`. If either moved, refuse rather than write a
    // function pointer into an unknown field.
    constexpr std::uint8_t sinkBytes[] = {
        0x48,0x8b,0x43,0x50,0x48,0x8b,0x88,0x50,0x43,0x00,0x00,0x48,0x85,0xc9,0x74};
    constexpr std::uint8_t printBytes[] = {
        0x55,0x48,0x89,0xe5,0x41,0x56,0x53,0x48,0x83,0xec,0x10,0x4c,0x8b,0x35};
    if (!ValidateEnginePreimage(base, span, printVa, printBytes, sizeof(printBytes)) ||
        !ValidateEnginePreimage(base, span, sinkVa, sinkBytes, sizeof(sinkBytes))) {
        LogFormat("[NorthstarPS4] script print sink profile mismatch; script output stays hidden\n");
        return false;
    }
    auto slot = reinterpret_cast<ScriptPrintFn*>(static_cast<char*>(shared) + kSharedStatePrintFuncOffset);
    ScriptPrintFn previous = *slot;
    if (previous == &ScriptPrint) return true;
    // A recycled shared state keeps a stale entry whose slot no longer points
    // at this sink. Returning early on the address match alone would then
    // leave the new VM uncaptured, which is how SERVER output could go quiet
    // after a few map loads, so the entry is refreshed rather than skipped.
    for (std::size_t i = 0; i < g_scriptPrintHookCount; ++i) {
        if (g_scriptPrintHooks[i].shared != shared) continue;
        g_scriptPrintHooks[i] = {shared, previous, label};
        *slot = &ScriptPrint;
        return true;
    }
    if (g_scriptPrintHookCount >= kMaxScriptPrintHooks) {
        // Drop the oldest rather than stop capturing; it belongs to a VM that
        // has already gone away.
        LogFormat("[NorthstarPS4] script print hook table full, evicting oldest\n");
        for (std::size_t i = 1; i < kMaxScriptPrintHooks; ++i) g_scriptPrintHooks[i - 1] = g_scriptPrintHooks[i];
        --g_scriptPrintHookCount;
    }
    g_scriptPrintHooks[g_scriptPrintHookCount++] = {shared, previous, label};
    *slot = &ScriptPrint;
    LogFormat("[NorthstarPS4] %s script print installed shared=%p previous=%p\n",
        label, shared, reinterpret_cast<void*>(previous));
    return true;
}

// Releases the entry for a VM that is being torn down. Called before the
// engine frees the shared state, so the pointer is still valid here; leaving
// the entry behind would both leak a slot and risk mislabelling a later VM
// that the allocator hands the same address.
void RemoveScriptPrint(void* shared) noexcept {
    for (std::size_t i = 0; i < g_scriptPrintHookCount; ++i) {
        if (g_scriptPrintHooks[i].shared != shared) continue;
        LogFormat("[NorthstarPS4] %s script print released shared=%p\n", g_scriptPrintHooks[i].label, shared);
        for (std::size_t j = i + 1; j < g_scriptPrintHookCount; ++j) g_scriptPrintHooks[j - 1] = g_scriptPrintHooks[j];
        --g_scriptPrintHookCount;
        return;
    }
}
