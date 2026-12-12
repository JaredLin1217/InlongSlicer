#include "SupportCacheBudget.hpp"
#include <atomic>

#ifdef _WIN32
#include <Windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <sys/sysinfo.h>
#endif

namespace Slic3r {

namespace { std::atomic<size_t> batch_reserved{0}; }

SupportBatchBudget::SupportBatchBudget(size_t requested, SupportMemorySnapshot memory)
    : SupportBatchBudget(requested, memory, 0)
{
}

SupportBatchBudget::SupportBatchBudget(size_t requested, SupportMemorySnapshot memory, size_t working_set)
{
    const size_t cache_limit = support_cache_budget(memory.physical, memory.available).cache_limit;
    constexpr size_t mib = size_t(1) << 20;
    // A rolling set prevents immediate retries of geometry already consumed
    // by this operation. Draw from the same shared reservation as the cache.
    const size_t working_limit = working_set > 0 && memory.physical > 0 && memory.available > 512 * mib ?
        std::min(size_t(96) * mib, (memory.available - 512 * mib) / 64) : 0;
    size_t reserved = batch_reserved.load();
    do {
        const size_t cache_bytes = reserved < cache_limit ? std::min(requested, cache_limit - reserved) : 0;
        const size_t working_bytes = reserved < working_limit ?
            std::min({requested, working_set, working_limit - reserved}) : 0;
        m_bytes = std::max(cache_bytes, working_bytes);
        if (m_bytes == 0)
            return;
    } while (!batch_reserved.compare_exchange_weak(reserved, reserved + m_bytes));
}

SupportBatchBudget::~SupportBatchBudget() { batch_reserved.fetch_sub(m_bytes); }

SupportMemorySnapshot support_memory_snapshot()
{
#ifdef _WIN32
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (!GlobalMemoryStatusEx(&memory))
        return {};
    // Physical RAM may still be free when this process has run out of commit
    // or address space. Only budget memory that can actually be allocated.
    const auto available = std::min({memory.ullAvailPhys, memory.ullAvailPageFile, memory.ullAvailVirtual});
    return {size_t(memory.ullTotalPhys), size_t(available)};
#elif defined(__APPLE__)
    uint64_t physical = 0;
    size_t physical_size = sizeof(physical);
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    vm_size_t page_size = 0;
    const mach_port_t host = mach_host_self();
    const bool ok = sysctlbyname("hw.memsize", &physical, &physical_size, nullptr, 0) == 0 &&
                    host_page_size(host, &page_size) == KERN_SUCCESS &&
                    host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) == KERN_SUCCESS;
    mach_port_deallocate(mach_task_self(), host);
    return ok ? SupportMemorySnapshot{size_t(physical), size_t(vm.free_count + vm.inactive_count) * size_t(page_size)} : SupportMemorySnapshot{};
#elif defined(__linux__)
    struct sysinfo memory{};
    return sysinfo(&memory) == 0 ? SupportMemorySnapshot{size_t(memory.totalram) * memory.mem_unit,
        (size_t(memory.freeram) + size_t(memory.bufferram)) * memory.mem_unit} : SupportMemorySnapshot{};
#else
    return {};
#endif
}

} // namespace Slic3r
