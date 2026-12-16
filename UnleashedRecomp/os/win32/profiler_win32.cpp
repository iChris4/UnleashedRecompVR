#include <os/profiler.h>
#include <os/logger.h>

#include <intrin.h>
#include <psapi.h>
#include <tlhelp32.h>

// The file is a sequence of 64-bit words, starting with FILE_MAGIC, then records:
//   RECORD_MODULE, base, size | the PE header's time stamp << 32, name length in
//     bytes, name (padded to whole words); the time stamp tells whether a file
//     on disk is the build that ran
//   RECORD_THREAD_NAME, thread id, name length in bytes, name (padded)
//   RECORD_SAMPLE | depth << 8 | thread id << 32, time in microseconds, `depth`
//     addresses from the innermost frame (the first is where the thread was,
//     the others are return addresses)
//   RECORD_THREAD_TIME | thread id << 32, time in microseconds, cycles the
//     thread ran since the last such record, cycles elapsed since then
//   RECORD_MARK, time in microseconds, text length in bytes, text (padded)
constexpr uint64_t FILE_MAGIC = 0x3130464F52505255ull; // "URPROF01"

constexpr uint64_t RECORD_MODULE = 1;
constexpr uint64_t RECORD_THREAD_NAME = 2;
constexpr uint64_t RECORD_SAMPLE = 3;
constexpr uint64_t RECORD_THREAD_TIME = 4;
constexpr uint64_t RECORD_MARK = 5;

constexpr uint32_t MAX_DEPTH = 64;
constexpr size_t BUFFER_WORDS = 1 << 20;

// A thread is sampled while it runs for at least this share of the time. Being
// sampled alone makes a waiting thread run for a third of a percent.
constexpr double BUSY_THRESHOLD = 0.01;

struct ProfiledModule
{
    uint64_t base;
    uint64_t size;
    const RUNTIME_FUNCTION* functions;
    uint32_t functionCount;
};

struct ProfiledThread
{
    uint32_t id;
    HANDLE handle;
    uint64_t cycles;
    uint64_t stackHigh;
    bool busy;
    bool present;
};

static std::atomic<bool> g_started;
static std::atomic<uint32_t> g_readingThreadId;
static LARGE_INTEGER g_frequency;
static LARGE_INTEGER g_startCounter;

// Threads are named from static initialisers, before the profiler starts, and
// the profiler's thread runs until the process ends: neither the names nor the
// profiler's own data are ever destroyed.
struct ThreadNames
{
    std::mutex mutex;
    std::vector<std::pair<uint32_t, std::string>> pending;
    std::vector<std::pair<uint64_t, std::string>> pendingMarks;
};

static ThreadNames& GetThreadNames()
{
    static ThreadNames* names = new ThreadNames();
    return *names;
}

static FILE* g_file;
static uint64_t* g_buffer;
static size_t g_bufferUsed;

// Sorted by base. Modules stay loaded once listed (they are pinned), so their
// function tables can be read without the loader's lock.
static std::vector<ProfiledModule>& g_modules = *new std::vector<ProfiledModule>();
static std::vector<ProfiledThread>& g_threads = *new std::vector<ProfiledThread>();

static uint64_t GetMicroseconds()
{
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return uint64_t(counter.QuadPart - g_startCounter.QuadPart) * 1000000ull / uint64_t(g_frequency.QuadPart);
}

static void WriteWords(const uint64_t* words, size_t count)
{
    if (g_bufferUsed + count > BUFFER_WORDS)
        return;

    memcpy(g_buffer + g_bufferUsed, words, count * sizeof(uint64_t));
    g_bufferUsed += count;
}

static void WriteNamedRecord(uint64_t type, uint64_t first, uint64_t second, bool hasSecond, const std::string& name)
{
    uint64_t header[4];
    size_t headerCount = 0;

    header[headerCount++] = type;
    header[headerCount++] = first;

    if (hasSecond)
        header[headerCount++] = second;

    header[headerCount++] = name.size();
    WriteWords(header, headerCount);

    std::vector<uint64_t> padded((name.size() + 7) / 8);
    memcpy(padded.data(), name.data(), name.size());
    WriteWords(padded.data(), padded.size());
}

static void FlushBuffer()
{
    if (g_bufferUsed != 0)
    {
        fwrite(g_buffer, sizeof(uint64_t), g_bufferUsed, g_file);
        fflush(g_file);
        g_bufferUsed = 0;
    }
}

static void RefreshModules()
{
    HMODULE handles[1024];
    DWORD needed = 0;

    if (!EnumProcessModules(GetCurrentProcess(), handles, sizeof(handles), &needed))
        return;

    size_t count = std::min<size_t>(needed / sizeof(HMODULE), std::size(handles));
    bool added = false;

    for (size_t i = 0; i < count; i++)
    {
        uint64_t base = reinterpret_cast<uint64_t>(handles[i]);

        if (std::any_of(g_modules.begin(), g_modules.end(), [&](const ProfiledModule& module) { return module.base == base; }))
            continue;

        // Keeps the module loaded for as long as the process runs.
        HMODULE pinned = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(handles[i]), &pinned) ||
            pinned != handles[i])
        {
            continue;
        }

        auto dosHeader = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        auto ntHeaders = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dosHeader->e_lfanew);

        if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE || ntHeaders->Signature != IMAGE_NT_SIGNATURE ||
            ntHeaders->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        {
            continue;
        }

        ProfiledModule module = {};
        module.base = base;
        module.size = ntHeaders->OptionalHeader.SizeOfImage;

        if (ntHeaders->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_EXCEPTION)
        {
            const IMAGE_DATA_DIRECTORY& directory = ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];

            if (directory.VirtualAddress != 0)
            {
                module.functions = reinterpret_cast<const RUNTIME_FUNCTION*>(base + directory.VirtualAddress);
                module.functionCount = directory.Size / sizeof(RUNTIME_FUNCTION);
            }
        }

        WCHAR path[MAX_PATH] = {};
        GetModuleFileNameW(handles[i], path, MAX_PATH);

        std::u8string name = std::filesystem::path(path).u8string();
        uint64_t sizeAndStamp = module.size | (uint64_t(ntHeaders->FileHeader.TimeDateStamp) << 32);
        WriteNamedRecord(RECORD_MODULE, module.base, sizeAndStamp, true, std::string(name.begin(), name.end()));

        g_modules.push_back(module);
        added = true;
    }

    if (added)
        std::sort(g_modules.begin(), g_modules.end(), [](const ProfiledModule& a, const ProfiledModule& b) { return a.base < b.base; });
}

// Lists the process's threads and marks those that ran since the last call.
static void RefreshThreads(uint64_t time, uint64_t elapsedCycles)
{
    for (auto& thread : g_threads)
        thread.present = false;

    DWORD processId = GetCurrentProcessId();
    DWORD ownId = GetCurrentThreadId();

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot != INVALID_HANDLE_VALUE)
    {
        THREADENTRY32 entry = {};
        entry.dwSize = sizeof(entry);

        for (BOOL found = Thread32First(snapshot, &entry); found; found = Thread32Next(snapshot, &entry))
        {
            if (entry.th32OwnerProcessID != processId || entry.th32ThreadID == ownId)
                continue;

            auto it = std::find_if(g_threads.begin(), g_threads.end(), [&](const ProfiledThread& thread) { return thread.id == entry.th32ThreadID; });
            if (it != g_threads.end())
            {
                it->present = true;
                continue;
            }

            HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
            if (handle == nullptr)
                continue;

            // A new thread is sampled until its first second tells whether it runs.
            ProfiledThread thread = {};
            thread.id = entry.th32ThreadID;
            thread.handle = handle;
            thread.busy = true;
            thread.present = true;
            QueryThreadCycleTime(handle, &thread.cycles);
            g_threads.push_back(thread);
        }

        CloseHandle(snapshot);
    }

    for (size_t i = 0; i < g_threads.size(); )
    {
        ProfiledThread& thread = g_threads[i];

        if (!thread.present)
        {
            CloseHandle(thread.handle);
            g_threads.erase(g_threads.begin() + i);
            continue;
        }

        uint64_t cycles = thread.cycles;
        if (QueryThreadCycleTime(thread.handle, &cycles) && elapsedCycles != 0)
        {
            uint64_t ran = cycles - thread.cycles;
            thread.cycles = cycles;
            thread.busy = double(ran) >= BUSY_THRESHOLD * double(elapsedCycles);

            if (ran != 0)
            {
                uint64_t record[4] = { RECORD_THREAD_TIME | (uint64_t(thread.id) << 32), time, ran, elapsedCycles };
                WriteWords(record, std::size(record));
            }
        }

        i++;
    }
}

static void WritePendingNames()
{
    std::vector<std::pair<uint32_t, std::string>> names;
    std::vector<std::pair<uint64_t, std::string>> marks;
    {
        ThreadNames& threadNames = GetThreadNames();
        std::lock_guard lock(threadNames.mutex);
        names.swap(threadNames.pending);
        marks.swap(threadNames.pendingMarks);
    }

    for (auto& [threadId, name] : names)
        WriteNamedRecord(RECORD_THREAD_NAME, threadId, 0, false, name);

    for (auto& [time, text] : marks)
        WriteNamedRecord(RECORD_MARK, time, 0, false, text);
}

static const ProfiledModule* FindModule(uint64_t address)
{
    size_t low = 0;
    size_t high = g_modules.size();

    while (low < high)
    {
        size_t middle = (low + high) / 2;

        if (g_modules[middle].base <= address)
            low = middle + 1;
        else
            high = middle;
    }

    if (low == 0)
        return nullptr;

    const ProfiledModule& module = g_modules[low - 1];
    return (address - module.base) < module.size ? &module : nullptr;
}

static const RUNTIME_FUNCTION* FindFunction(const ProfiledModule& module, uint32_t offset)
{
    size_t low = 0;
    size_t high = module.functionCount;

    while (low < high)
    {
        size_t middle = (low + high) / 2;

        if (module.functions[middle].BeginAddress <= offset)
            low = middle + 1;
        else
            high = middle;
    }

    if (low == 0)
        return nullptr;

    const RUNTIME_FUNCTION* function = &module.functions[low - 1];
    if (offset >= function->EndAddress)
        return nullptr;

    // An entry may refer to another one.
    if ((function->UnwindData & 1) != 0)
        function = reinterpret_cast<const RUNTIME_FUNCTION*>(module.base + (function->UnwindData & ~1u));

    return function;
}

// Walks a suspended thread's stack. Nothing here may take a lock or allocate:
// the suspended thread could hold the lock. A fault (a stack that does not
// unwind as its code says) ends the walk.
static uint32_t CaptureStack(CONTEXT& context, uint64_t stackHigh, uint64_t* addresses)
{
    uint32_t depth = 0;

    __try
    {
        addresses[depth++] = context.Rip;

        while (depth < MAX_DEPTH)
        {
            uint64_t stackPointer = context.Rsp;
            if (stackPointer + 8 > stackHigh)
                break;

            const ProfiledModule* module = FindModule(context.Rip);
            const RUNTIME_FUNCTION* function = (module != nullptr && module->functions != nullptr) ?
                FindFunction(*module, uint32_t(context.Rip - module->base)) : nullptr;

            if (function != nullptr)
            {
                void* handlerData = nullptr;
                DWORD64 establisherFrame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, module->base, context.Rip, const_cast<PRUNTIME_FUNCTION>(function),
                    &context, &handlerData, &establisherFrame, nullptr);
            }
            else if (depth == 1 || module != nullptr)
            {
                // A leaf function: the return address is at the top of the stack.
                context.Rip = *reinterpret_cast<const DWORD64*>(stackPointer);
                context.Rsp = stackPointer + 8;
            }
            else
            {
                break;
            }

            if (context.Rip == 0 || context.Rsp <= stackPointer || context.Rsp > stackHigh || (context.Rsp & 7) != 0)
                break;

            addresses[depth++] = context.Rip;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }

    return depth;
}

static void SampleThread(ProfiledThread& thread, uint64_t time)
{
    // Room for the record is made sure of before the thread stops.
    if (g_bufferUsed + 2 + MAX_DEPTH > BUFFER_WORDS)
        return;

    uint64_t* record = g_buffer + g_bufferUsed;

    if (SuspendThread(thread.handle) == DWORD(-1))
        return;

    CONTEXT context;
    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;

    uint32_t depth = 0;

    if (GetThreadContext(thread.handle, &context))
    {
        // The end of the stack's committed pages (a system call, no lock of the process's).
        if (context.Rsp < thread.stackHigh - 0x4000000 || context.Rsp >= thread.stackHigh)
        {
            MEMORY_BASIC_INFORMATION information;
            thread.stackHigh = VirtualQuery(reinterpret_cast<LPCVOID>(context.Rsp), &information, sizeof(information)) != 0 ?
                reinterpret_cast<uint64_t>(information.BaseAddress) + information.RegionSize : 0;
        }

        g_readingThreadId = GetCurrentThreadId();
        depth = CaptureStack(context, thread.stackHigh, record + 2);
        g_readingThreadId = 0;
    }

    ResumeThread(thread.handle);

    if (depth != 0)
    {
        record[0] = RECORD_SAMPLE | (uint64_t(depth) << 8) | (uint64_t(thread.id) << 32);
        record[1] = time;
        g_bufferUsed += 2 + depth;
    }
}

static void ProfilerThread()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    // A timer of the system's finest resolution (Windows 10 1803), or the
    // millisecond sleep timeBeginPeriod(1) allows.
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);

    uint64_t lastRefresh = 0;
    uint64_t lastRefreshCycles = __rdtsc();
    bool first = true;

    while (true)
    {
        uint64_t time = GetMicroseconds();

        if (first || time - lastRefresh >= 1000000)
        {
            uint64_t cycles = __rdtsc();

            RefreshModules();
            RefreshThreads(time, first ? 0 : cycles - lastRefreshCycles);
            WritePendingNames();
            FlushBuffer();

            lastRefresh = time;
            lastRefreshCycles = cycles;
            first = false;
        }

        for (auto& thread : g_threads)
        {
            if (thread.busy)
                SampleThread(thread, time);
        }

        if (timer != nullptr)
        {
            LARGE_INTEGER dueTime;
            dueTime.QuadPart = -10000; // 1 ms
            SetWaitableTimer(timer, &dueTime, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, INFINITE);
        }
        else
        {
            Sleep(1);
        }
    }
}

void os::profiler::Start(const std::filesystem::path& path)
{
    if (g_started.exchange(true))
        return;

    g_file = _wfopen(path.c_str(), L"wb");
    if (g_file == nullptr)
    {
        LOGFN_ERROR("Profiler: could not write to {}.", reinterpret_cast<const char*>(path.u8string().c_str()));
        return;
    }

    QueryPerformanceFrequency(&g_frequency);
    QueryPerformanceCounter(&g_startCounter);

    g_buffer = new uint64_t[BUFFER_WORDS];
    WriteWords(&FILE_MAGIC, 1);

    LOGFN("Profiler: sampling the threads that run into {}.", reinterpret_cast<const char*>(path.u8string().c_str()));

    std::thread(ProfilerThread).detach();
}

void os::profiler::NameThread(uint32_t threadId, const char* name)
{
    if (name == nullptr)
        return;

    // Names given before the profiler starts are kept for it.
    ThreadNames& threadNames = GetThreadNames();
    std::lock_guard lock(threadNames.mutex);
    threadNames.pending.emplace_back(threadId, name);
}

void os::profiler::Mark(const std::string& text)
{
    if (!g_started || g_file == nullptr)
        return;

    ThreadNames& threadNames = GetThreadNames();
    std::lock_guard lock(threadNames.mutex);
    threadNames.pendingMarks.emplace_back(GetMicroseconds(), text);
}

bool os::profiler::IsReadingStack()
{
    return g_readingThreadId != 0 && g_readingThreadId == GetCurrentThreadId();
}
