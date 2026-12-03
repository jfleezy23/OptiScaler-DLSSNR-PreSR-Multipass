#pragma once
#include <algorithm>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

// The DX12 input/proxy has one device/session. Reserve lifecycle work under a short leaf lock;
// never hold it across a driver call, module operation, callback or NR GPU drain.
namespace NgxDx12Session
{
class Admission
{
    enum class Work
    {
        None,
        Initialize,
        NativeInitialize,
        Shutdown
    };
    std::mutex mutex;
    std::vector<void*> clients;
    void* device = nullptr;
    void* retryOwner = nullptr;
    bool accepted = false, native = false, retry = false, retryInternal = false;
    Work busy = Work::None;
    std::thread::id ownerThread;
    unsigned nativePermits = 0, nativeChildren = 0;

  public:
    class Operation
    {
        friend class Admission;
        Admission* session = nullptr;
        Work work = Work::None;
        void* client = nullptr;
        bool allowed = false, added = false, internal = false, child = false;
        explicit Operation(bool allow) : allowed(allow) {}
        Operation(Admission& owner, Work action, void* module, bool inserted, bool self, bool nested = false)
            : session(&owner), work(action), client(module), allowed(true), added(inserted), internal(self),
              child(nested)
        {
        }

      public:
        Operation() = default;
        Operation(const Operation&) = delete;
        Operation& operator=(const Operation&) = delete;
        Operation(Operation&& other) noexcept
            : session(std::exchange(other.session, nullptr)), work(other.work), client(other.client),
              allowed(other.allowed), added(other.added), internal(other.internal), child(other.child)
        {
        }
        ~Operation() { Complete(false); }
        explicit operator bool() const { return allowed; }
        bool ShouldRun() const { return allowed && work != Work::None; }
        void Complete(bool success)
        {
            if (auto* owner = std::exchange(session, nullptr))
                owner->Finish(work, client, added, internal, child, success);
        }
    };

    class NativePermit
    {
        friend class Admission;
        Admission* session = nullptr;
        explicit NativePermit(Admission* owner) : session(owner) {}

      public:
        NativePermit(const NativePermit&) = delete;
        NativePermit& operator=(const NativePermit&) = delete;
        NativePermit(NativePermit&& other) noexcept : session(std::exchange(other.session, nullptr)) {}
        ~NativePermit()
        {
            if (session)
            {
                std::lock_guard lock(session->mutex);
                --session->nativePermits;
            }
        }
    };

    Operation BeginInit(void* client, void* requestedDevice, bool internal)
    {
        const auto thread = std::this_thread::get_id();
        std::lock_guard lock(mutex);
        if (!requestedDevice || (!internal && !client) || busy != Work::None || retry ||
            (device && requestedDevice != device))
            return {};
        const bool added = !internal && std::find(clients.begin(), clients.end(), client) == clients.end();
        // Allocate membership before native work. Failed initialization removes this tentative owner.
        if (added)
            clients.push_back(client);
        if (accepted)
            return Operation(true);
        device = requestedDevice;
        busy = Work::Initialize;
        ownerThread = thread;
        return Operation(*this, Work::Initialize, client, added, internal);
    }

    NativePermit PermitNativeChild()
    {
        const auto thread = std::this_thread::get_id();
        std::lock_guard lock(mutex);
        const bool permit = busy == Work::Initialize && ownerThread == thread;
        if (permit)
            ++nativePermits;
        return NativePermit(permit ? this : nullptr);
    }

    Operation BeginNative(void* requestedDevice)
    {
        const auto thread = std::this_thread::get_id();
        std::lock_guard lock(mutex);
        if (!requestedDevice || retry || (device && requestedDevice != device))
            return {};
        if (busy != Work::None)
        {
            // Only the explicitly permitted private preload can nest. Public callback entry never borrows it.
            if (busy != Work::Initialize || ownerThread != thread || !nativePermits || nativeChildren)
                return {};
            ++nativeChildren;
            return Operation(*this, Work::NativeInitialize, nullptr, false, true, true);
        }
        device = requestedDevice;
        busy = Work::NativeInitialize;
        ownerThread = thread;
        return Operation(*this, Work::NativeInitialize, nullptr, false, true);
    }

    Operation BeginShutdown(void* client, void* requestedDevice, bool internal)
    {
        const auto thread = std::this_thread::get_id();
        std::lock_guard lock(mutex);
        if (busy != Work::None || (device && requestedDevice && requestedDevice != device))
            return {};
        if (retry && (client != retryOwner || internal != retryInternal))
            return {};
        const auto member = std::find(clients.begin(), clients.end(), client);
        if (!internal && (client == nullptr || member == clients.end()))
            return Operation(true);
        if (internal && !clients.empty())
            return Operation(true);
        if (!internal && clients.size() > 1)
        {
            clients.erase(member);
            return Operation(true);
        }
        if (!accepted && !native && !retry)
            return Operation(true);
        busy = Work::Shutdown;
        ownerThread = thread;
        return Operation(*this, Work::Shutdown, client, false, internal);
    }

  private:
    void Finish(Work work, void* client, bool added, bool internal, bool child, bool success)
    {
        std::lock_guard lock(mutex);
        if (child)
        {
            native |= success;
            --nativeChildren;
            return;
        }
        if (work == Work::Initialize)
        {
            accepted |= success;
            if (!success && added)
                clients.erase(std::remove(clients.begin(), clients.end(), client), clients.end());
        }
        else if (work == Work::NativeInitialize)
            native |= success;
        else if (work == Work::Shutdown)
        {
            retry = !success;
            retryOwner = success ? nullptr : client;
            retryInternal = !success && internal;
            if (success)
            {
                clients.clear();
                accepted = native = false;
            }
        }
        if (!accepted && !native && clients.empty() && !retry)
            device = nullptr;
        busy = Work::None;
        ownerThread = {};
    }
};

inline Admission& Global()
{
    static Admission session;
    return session;
}
} // namespace NgxDx12Session
