#pragma once

#include <atomic>
#include <mutex>
#include <set>

// Only bookkeeping may run under this lock: never load, unload or initialize a DLL.
class LoaderModuleRegistry
{
    std::mutex _mutex;
    std::set<void*> _modules;
    std::atomic<bool> _closed = false;

  public:
    void Record(void* module)
    {
        if (_closed.load())
            return;

        std::lock_guard lock(_mutex);
        if (!_closed.load())
            _modules.insert(module);
    }

    std::set<void*> TryTakeForDetach()
    {
        if (_closed.exchange(true))
            return {};

        // DllMain owns the loader lock. Never wait for a thread that could need it.
        // If a writer is busy, retain the modules for the rest of the process.
        std::unique_lock lock(_mutex, std::try_to_lock);
        std::set<void*> modules;
        if (lock.owns_lock())
            modules.swap(_modules);
        return modules;
    }
};
