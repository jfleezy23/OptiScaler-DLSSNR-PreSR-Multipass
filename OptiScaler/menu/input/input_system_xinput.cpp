#include "pch.h"
#include "input_system_internal.h"

#include <algorithm>
#include <bitset>
#include <condition_variable>
#include <intrin.h>
#include <utility>
#include <vector>

#include <detours/detours.h>
#include <proxies/KernelBase_Proxy.h>

namespace OptiInput
{
namespace
{
constexpr const wchar_t* moduleNames[] = {
    L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll", L"xinput1_2.dll", L"xinput1_1.dll",
};
enum Api : size_t
{
    State,
    StateEx,
    Keystroke,
    Vibration,
    ApiCount
};
const char* const exports[] = { "XInputGetState", MAKEINTRESOURCEA(100), "XInputGetKeystroke", "XInputSetState" };
constexpr unsigned MaxDrain = 256;

struct Entry
{
    FARPROC target = nullptr;
    PVOID original = nullptr; // Only the first slot for an aliased address owns the detour.
};
struct Slot
{
    std::array<HMODULE, ApiCount + 1> owners {};
    std::array<Entry, ApiCount> entries {};
    std::array<std::bitset<64>, XUSER_MAX_COUNT> down {};
    std::vector<XINPUT_KEYSTROKE> releases;
    bool keystrokeObserved = false;
    bool readingKeys = false;
    bool drainPending = false;
};
std::array<Slot, std::size(moduleNames)> slots {};
unsigned activeCalls = 0;
unsigned long long generation = 0;
bool incompatibleExports = false;
std::condition_variable_any keyReadFinished;

bool Blocked() { return _state.Initialized && (ShouldBlockKeyboardInputLocked() || ShouldBlockMouseInputLocked()); }

struct ActiveCall
{
    ActiveCall() { ++activeCalls; }
    ~ActiveCall() { --activeCalls; }
};

struct OriginalCall
{
    explicit OriginalCall(std::unique_lock<std::recursive_mutex>& lock) : lock(lock) { lock.unlock(); }
    ~OriginalCall() { lock.lock(); }
    std::unique_lock<std::recursive_mutex>& lock;
    ActiveCall active;
    ScopedHookBypass bypass;
};

template <size_t Index, Api Kind> __declspec(noinline) DWORD WINAPI ReadState(DWORD user, XINPUT_STATE* out)
{
    // Capture at the actual entry: the helper's return address would always identify OptiScaler.
    void* caller = _ReturnAddress();
    std::unique_lock lock(_state.Mutex);
    if (incompatibleExports)
        return ERROR_NOT_SUPPORTED;
    const auto original = reinterpret_cast<XInputGetState_t>(slots[Index].entries[Kind].original);
    if (!original)
        return out ? ERROR_DEVICE_NOT_CONNECTED : ERROR_BAD_ARGUMENTS;

    bool block = out && Blocked();
    if (block)
    {
        // VirtualQuery identifies the image without taking the loader lock.
        MEMORY_BASIC_INFORMATION image {};
        if (VirtualQuery(caller, &image, sizeof(image)) && dllModule && image.AllocationBase == dllModule)
            block = false;
    }
    if (out && !bypassHookDepth)
    {
        ++_state.XInputGetStateCallCount;
        if (block)
            ++_state.XInputGetStateBlockedCount;
        else
            ++_state.XInputGetStatePassedCount;
    }
    OriginalCall call(lock);
    const DWORD result = original(user, out);
    if (block)
    {
        if (result == ERROR_SUCCESS)
            out->Gamepad = {};
        else
            *out = {};
    }
    return result;
}

bool Tracked(const XINPUT_KEYSTROKE& key)
{
    return key.UserIndex < XUSER_MAX_COUNT && key.VirtualKey >= VK_PAD_A && key.VirtualKey < VK_PAD_A + 64;
}
bool TakeRelease(Slot& slot, const XINPUT_KEYSTROKE& key)
{
    if (!Tracked(key) || !(key.Flags & XINPUT_KEYSTROKE_KEYUP))
        return false;
    auto down = slot.down[key.UserIndex][key.VirtualKey - VK_PAD_A];
    if (!down)
        return false;
    down = false;
    return true;
}

void DrainPending(Slot& slot, XInputGetKeystroke_t original, std::unique_lock<std::recursive_mutex>& lock)
{
    if (!std::exchange(slot.drainPending, false))
        return;
    for (DWORD user = 0; user < XUSER_MAX_COUNT; ++user)
        for (unsigned i = 0; i < MaxDrain; ++i)
        {
            XINPUT_KEYSTROKE key {};
            if (incompatibleExports)
                return;
            DWORD result;
            {
                OriginalCall call(lock);
                result = original(user, 0, &key);
            }
            if (result != ERROR_SUCCESS || incompatibleExports)
                break;
            if (TakeRelease(slot, key))
                slot.releases.push_back(key);
        }
}

// A focus/menu transition never waits for a poll holding the provider's locks.
// Its drain follows the in-flight poll's bookkeeping before the next reader runs.
struct StreamRead
{
    Slot& slot;
    XInputGetKeystroke_t original;
    std::unique_lock<std::recursive_mutex>& lock;
    ~StreamRead()
    {
        if (!incompatibleExports)
            DrainPending(slot, original, lock);
        slot.readingKeys = false;
        keyReadFinished.notify_all();
    }
};

template <size_t Index> DWORD WINAPI ReadKey(DWORD user, DWORD reserved, PXINPUT_KEYSTROKE out)
{
    std::unique_lock lock(_state.Mutex);
    if (incompatibleExports)
        return ERROR_NOT_SUPPORTED;
    auto& slot = slots[Index];
    const auto original = reinterpret_cast<XInputGetKeystroke_t>(slot.entries[Keystroke].original);
    if (!original)
        return ERROR_DEVICE_NOT_CONNECTED;
    const bool nested = bypassHookDepth != 0;
    auto read = [&](PXINPUT_KEYSTROKE key)
    {
        OriginalCall call(lock);
        return original(user, reserved, key);
    };
    if (nested || !out || reserved || (user >= XUSER_MAX_COUNT && user != XUSER_INDEX_ANY))
        return read(out);
    ActiveCall active;
    keyReadFinished.wait(lock, [&] { return !slot.readingKeys; });
    if (incompatibleExports)
        return ERROR_NOT_SUPPORTED;
    slot.readingKeys = true;
    slot.keystrokeObserved = true;
    StreamRead stream { slot, original, lock };
    DrainPending(slot, original, lock);
    if (incompatibleExports)
        return ERROR_NOT_SUPPORTED;
    const bool block = Blocked();
    ++_state.XInputGetKeystrokeCallCount;
    if (block)
        ++_state.XInputGetKeystrokeBlockedCount;
    else
        ++_state.XInputGetKeystrokePassedCount;

    auto owed = std::find_if(slot.releases.begin(), slot.releases.end(),
                             [user](const auto& key) { return user == XUSER_INDEX_ANY || key.UserIndex == user; });
    if (owed != slot.releases.end())
    {
        *out = *owed;
        slot.releases.erase(owed);
        return ERROR_SUCCESS;
    }
    if (!block)
    {
        const DWORD result = read(out);
        if (result == ERROR_SUCCESS && Tracked(*out))
        {
            if (out->Flags & XINPUT_KEYSTROKE_KEYUP)
                TakeRelease(slot, *out);
            else if (out->Flags & XINPUT_KEYSTROKE_KEYDOWN)
                slot.down[out->UserIndex].set(out->VirtualKey - VK_PAD_A);
        }
        return result;
    }
    for (unsigned i = 0; i < MaxDrain; ++i)
    {
        XINPUT_KEYSTROKE key {};
        const DWORD result = read(&key);
        if (result != ERROR_SUCCESS)
        {
            *out = {};
            return result;
        }
        if (TakeRelease(slot, key))
        {
            *out = key;
            return ERROR_SUCCESS;
        }
    }
    *out = {};
    return ERROR_EMPTY;
}

template <size_t Index> DWORD WINAPI WriteVibration(DWORD user, XINPUT_VIBRATION* vibration)
{
    std::unique_lock lock(_state.Mutex);
    if (incompatibleExports)
        return ERROR_NOT_SUPPORTED;
    const auto original = reinterpret_cast<XInputSetState_t>(slots[Index].entries[Vibration].original);
    if (!original)
        return ERROR_DEVICE_NOT_CONNECTED;
    const bool block = vibration && Blocked();
    if (!bypassHookDepth)
    {
        ++_state.XInputSetStateCallCount;
        if (block)
            ++_state.XInputSetStateBlockedCount;
        else
            ++_state.XInputSetStatePassedCount;
    }
    XINPUT_VIBRATION zero {};
    OriginalCall call(lock);
    return original(user, block ? &zero : vibration);
}

template <size_t Index> std::array<PVOID, ApiCount> DetoursFor()
{
    return { reinterpret_cast<PVOID>(&ReadState<Index, State>), reinterpret_cast<PVOID>(&ReadState<Index, StateEx>),
             reinterpret_cast<PVOID>(&ReadKey<Index>), reinterpret_cast<PVOID>(&WriteVibration<Index>) };
}
template <size_t... I> auto MakeDetours(std::index_sequence<I...>) { return std::array { DetoursFor<I>()... }; }
const auto detours = MakeDetours(std::make_index_sequence<std::size(moduleNames)> {});

void RefreshSnapshot()
{
    std::array<bool, ApiCount> present {};
    _state.XInputModule = nullptr;
    for (const Slot& slot : slots)
    {
        if (!slot.owners[0])
            continue;
        if (!_state.XInputModule)
            _state.XInputModule = slot.owners[0];
        for (size_t k = 0; k < ApiCount; ++k)
            present[k] = present[k] || slot.entries[k].target;
    }
    _state.XInputModuleLoaded = _state.XInputModule != nullptr;
    _state.XInputGetStateHookInstalled = present[State];
    _state.XInputGetStateExHookInstalled = present[StateEx];
    _state.XInputGetKeystrokeHookInstalled = present[Keystroke];
    _state.XInputSetStateHookInstalled = present[Vibration];
}

// Each alias is called through its physical target's one detour and stream.
bool OwnsTarget(FARPROC target)
{
    for (const Slot& slot : slots)
        for (const Entry& entry : slot.entries)
            if (entry.original && entry.target == target)
                return true;
    return false;
}

LONG ChangeHooks(bool install, size_t first, size_t end)
{
    LONG result = DetourTransactionBegin();
    if (result != NO_ERROR)
    {
        if (result != ERROR_INVALID_OPERATION)
            DetourTransactionAbort();
        return result;
    }
    result = DetourUpdateThread(GetCurrentThread());
    for (size_t i = first; result == NO_ERROR && i < end; ++i)
        for (size_t k = 0; result == NO_ERROR && k < ApiCount; ++k)
        {
            auto& entry = slots[i].entries[k];
            if (!entry.original)
                continue;
            result =
                install ? DetourAttach(&entry.original, detours[i][k]) : DetourDetach(&entry.original, detours[i][k]);
        }
    if (result == NO_ERROR)
        return DetourTransactionCommit();
    DetourTransactionAbort();
    return result;
}

struct ResolvedModule
{
    std::array<HMODULE, ApiCount + 1> owners {};
    std::array<FARPROC, ApiCount> targets {};
    ~ResolvedModule()
    {
        for (auto h : owners)
            if (h)
                FreeLibrary(h);
    }
    bool Resolve(size_t index)
    {
        if (!GetModuleHandleExW(0, moduleNames[index], &owners[0]))
            return false;
        for (size_t k = 0; k < ApiCount; ++k)
        {
            targets[k] = KernelBaseProxy::GetProcAddress_()(owners[0], exports[k]);
            if (targets[k] && !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                                  reinterpret_cast<LPCWSTR>(targets[k]), &owners[k + 1]))
                return false;
        }
        return std::any_of(targets.begin(), targets.end(), [](FARPROC p) { return p != nullptr; });
    }
};
} // namespace

void UpdateXInputIntegration()
{
    std::array<bool, slots.size()> missing {};
    unsigned long long session;
    {
        std::unique_lock lock(_state.Mutex);
        if (!_state.Initialized || !_state.HooksInstalled)
            return;
        session = generation;
        for (size_t i = 0; i < slots.size(); ++i)
            missing[i] = !slots[i].owners[0];
    }
    // Resolve all currently available candidates before modifying any physical entry.
    std::array<ResolvedModule, slots.size()> found {};
    std::array<bool, slots.size()> ready {};
    for (size_t i = 0; i < slots.size(); ++i)
        ready[i] = missing[i] && found[i].Resolve(i);

    std::unique_lock lock(_state.Mutex);
    if (session != generation || !_state.Initialized || !_state.HooksInstalled)
        return;
    if (!incompatibleExports && std::none_of(ready.begin(), ready.end(), [](bool value) { return value; }))
        return;

    std::array<std::pair<FARPROC, size_t>, slots.size() * ApiCount> seen {};
    size_t count = 0;
    bool conflict = false;
    for (size_t i = 0; i < slots.size(); ++i)
    {
        for (size_t k = 0; k < ApiCount; ++k)
        {
            auto target = slots[i].owners[0] ? slots[i].entries[k].target : ready[i] ? found[i].targets[k] : nullptr;
            if (!target)
                continue;
            const size_t signature = k == StateEx ? State : k;
            for (size_t j = 0; j < count; ++j)
                if (seen[j].first == target && seen[j].second != signature)
                    conflict = true;
            seen[count++] = { target, signature };
        }
    }
    // A shared physical entry with incompatible signatures cannot be handled by a typed detour.
    // Quarantine before retiring existing hooks: a failed detach must not interpret either buffer.
    if (conflict || (incompatibleExports && _state.XInputModuleLoaded))
    {
        if (!incompatibleExports)
            LOG_WARN("XInput exports share an address across incompatible signatures; disabling XInput capture");
        incompatibleExports = true;
        std::vector<HMODULE> release;
        if (_state.XInputModuleLoaded)
            RemoveXInputHooksLocked(release);
        lock.unlock();
        for (HMODULE owner : release)
            FreeLibrary(owner);
        return;
    }
    incompatibleExports = false;
    for (size_t i = 0; i < slots.size(); ++i)
    {
        auto& slot = slots[i];
        if (slot.owners[0] || !ready[i])
            continue;
        for (size_t k = 0; k < ApiCount; ++k)
        {
            const auto p = found[i].targets[k];
            if (p)
                slot.entries[k] = { p, OwnsTarget(p) ? nullptr : reinterpret_cast<PVOID>(p) };
        }
        const LONG result = ChangeHooks(true, i, i + 1);
        if (result != NO_ERROR)
        {
            LOG_WARN("XInput hook installation failed result:{} module:{}", result, i);
            slot = {};
            continue;
        }
        slot.owners.swap(found[i].owners);
        RefreshSnapshot();
    }
}

bool RemoveXInputHooksLocked(std::vector<HMODULE>& release)
{
    ++generation;
    if (activeCalls)
        return false;
    if (_state.XInputModuleLoaded)
    {
        const LONG result = ChangeHooks(false, 0, slots.size());
        if (result != NO_ERROR)
        {
            LOG_WARN("XInput hook removal failed result:{}; retaining trampolines for retry", result);
            return false;
        }
    }
    for (auto& slot : slots)
    {
        for (auto owner : slot.owners)
            if (owner)
                release.push_back(owner);
        slot = {};
    }
    RefreshSnapshot();
    return true;
}

void RequestXInputDrainLocked()
{
    // The caller may hold the recursive input mutex several levels deep. Mark only.
    // Export presence does not prove a proxy can forward it. Only drain streams
    // the client actually polled; leave an unused provider's queue untouched.
    for (auto& slot : slots)
        if (slot.keystrokeObserved && slot.entries[Keystroke].original)
            slot.drainPending = true;
}

void FlushXInputDrains()
{
    std::unique_lock lock(_state.Mutex);
    if (incompatibleExports || bypassHookDepth)
        return;
    for (auto& slot : slots)
    {
        if (!slot.drainPending || slot.readingKeys)
            continue; // An in-flight reader drains after recording its result.
        const auto original = reinterpret_cast<XInputGetKeystroke_t>(slot.entries[Keystroke].original);
        if (!original)
            continue;
        ActiveCall active;
        slot.readingKeys = true;
        StreamRead stream { slot, original, lock };
        DrainPending(slot, original, lock);
    }
}
} // namespace OptiInput
