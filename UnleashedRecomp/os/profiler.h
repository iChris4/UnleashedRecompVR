#pragma once

// A sampling profiler built into the game (--profile): about a thousand times
// a second, the stack of every thread of the process that has been using the
// CPU is written to a file, for tools/profile/summarise_profile.py to turn
// into where each thread spends its time.
namespace os::profiler
{
#ifdef _WIN32
    // Starts sampling into `path`. Does nothing when already started.
    void Start(const std::filesystem::path& path);

    // The name a thread's samples are reported under.
    void NameThread(uint32_t threadId, const char* name);

    // Puts a line of text among the samples, at the current time (figures of
    // the frames just drawn, to relate samples to). Does nothing when off.
    void Mark(const std::string& text);

    // Whether the calling thread is the profiler's while it reads another
    // thread's stack: a fault there is handled and is not a crash.
    bool IsReadingStack();
#else
    inline void Start(const std::filesystem::path& path) {}
    inline void NameThread(uint32_t threadId, const char* name) {}
    inline void Mark(const std::string& text) {}
    inline bool IsReadingStack() { return false; }
#endif
}
