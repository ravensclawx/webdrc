// What the host operating system provides differently on Linux and Windows: a small lock, thread names
// and priority, a monotonic tick counter, the program's own path, and an atomic exchange of two directories.
// Everything else in the emulator is written against the C++ standard library and POSIX.
#pragma once
#if defined(_MSC_VER) && defined(_M_X64)
#include <immintrin.h>
#endif
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include <mutex>
#include <thread>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/clonefile.h>
#include <copyfile.h>
#elif !defined(__EMSCRIPTEN__)
#include <linux/fs.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#endif
#endif

namespace host {

// A lock held for a short time: std::mutex (a futex on Linux, an SRW lock on Windows), cheap when uncontended.
// Default-constructed unlocked, usable as a static.
class UnfairLock {
public:
    constexpr UnfairLock() = default;
    UnfairLock(const UnfairLock&) = delete;
    UnfairLock& operator=(const UnfairLock&) = delete;
    void lock() { m_.lock(); }
    bool try_lock() { return m_.try_lock(); }
    void unlock() { m_.unlock(); }
private:
    std::mutex m_;
};

// Names the calling thread (shown by debuggers and profilers; Linux keeps the first 15 characters).
inline void SetThreadName(const char* name) {
#if defined(_WIN32)
    wchar_t w[64]{};
    for (size_t i = 0; i < 63 && name[i]; i++) w[i] = wchar_t(static_cast<unsigned char>(name[i]));
    SetThreadDescription(GetCurrentThread(), w);
#elif defined(__APPLE__)
    pthread_setname_np(name);
#elif defined(__EMSCRIPTEN__)
    (void)name;
#else
    char shortName[16]{};
    std::strncpy(shortName, name, sizeof shortName - 1);
    pthread_setname_np(pthread_self(), shortName);
#endif
}

// Asks the scheduler to treat the calling thread as latency-critical (an emulated processor or the display).
// On heterogeneous Linux CPUs (Apple Silicon P+E, Intel Hybrid, ARM big.LITTLE), SetThreadPerformance()
// steers emulated CPU/GPU/DSP threads onto the high-frequency performance core cluster (sharing the larger
// P-cluster L2 cache), while SetThreadInteractive() keeps background I/O/video threads free to use all cores.
namespace detail {
#if defined(__linux__)
struct CpuTopology {
    cpu_set_t all{};
    cpu_set_t perf{};
    bool hasHetero = false;
    unsigned perfCount = 0;
    CpuTopology() {
        CPU_ZERO(&all);
        CPU_ZERO(&perf);
        if (sched_getaffinity(0, sizeof(all), &all) != 0) return;
        unsigned long freqs[CPU_SETSIZE]{};
        unsigned long maxFreq = 0, minFreq = ~0ul;
        int nCpus = 0;
        for (int c = 0; c < CPU_SETSIZE; c++) {
            if (!CPU_ISSET(c, &all)) continue;
            char path[128];
            std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", c);
            FILE* f = std::fopen(path, "r");
            if (!f) {
                std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
                f = std::fopen(path, "r");
            }
            if (!f) continue;
            unsigned long khz = 0;
            if (std::fscanf(f, "%lu", &khz) == 1 && khz > 0) {
                freqs[c] = khz;
                if (khz > maxFreq) maxFreq = khz;
                if (khz < minFreq) minFreq = khz;
                nCpus++;
            }
            std::fclose(f);
        }
        if (nCpus >= 4 && maxFreq > 0 && minFreq < maxFreq * 9ul / 10ul) {
            int pCount = 0;
            for (int c = 0; c < CPU_SETSIZE; c++) {
                if (freqs[c] >= maxFreq * 9ul / 10ul) { CPU_SET(c, &perf); pCount++; }
            }
            if (pCount >= 2 && pCount < nCpus) {
                hasHetero = true;
                perfCount = unsigned(pCount);
            }
        }
    }
};
inline const CpuTopology& Topology() {
    static const CpuTopology topo;
    return topo;
}
#endif
} // namespace detail

inline unsigned PerformanceCoreCount() {
#if defined(__linux__)
    const auto& t = detail::Topology();
    if (t.hasHetero && t.perfCount > 0) return t.perfCount;
#endif
    const unsigned hw = std::thread::hardware_concurrency();
    return hw ? hw : 1u;
}

inline void SetThreadInteractive() {
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__ANDROID__)
    ::setpriority(PRIO_PROCESS, 0, -8);
    ::prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
    const auto& t = detail::Topology();
    if (t.hasHetero) ::sched_setaffinity(0, sizeof(cpu_set_t), &t.all);
#elif defined(__linux__)
    ::prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
    const auto& t = detail::Topology();
    if (t.hasHetero) pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &t.all);
#endif
}

inline void SetThreadPerformance() {
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__ANDROID__)
    ::setpriority(PRIO_PROCESS, 0, -10);
    ::prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
    const auto& t = detail::Topology();
    if (t.hasHetero) ::sched_setaffinity(0, sizeof(cpu_set_t), &t.perf);
#elif defined(__linux__)
    ::prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
    const auto& t = detail::Topology();
    if (t.hasHetero) pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &t.perf);
#endif
}

// A monotonic counter for measuring host time, and its length in nanoseconds per tick.
// Nanoseconds: CLOCK_MONOTONIC, or QueryPerformanceCounter scaled.
inline uint64_t Ticks() {
#if defined(_WIN32)
    static const double nsPerCount = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1e9 / double(f.QuadPart); }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return uint64_t(double(c.QuadPart) * nsPerCount);
#else
    timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
#endif
}
inline double NanosPerTick() { return 1.0; }

// The running program's own file, or empty.
inline std::string ExecutablePath() {
#if defined(_WIN32)
    wchar_t w[4096]; const DWORD n = GetModuleFileNameW(nullptr, w, 4096);
    if (n == 0 || n >= 4096) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, w, int(n), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, int(n), out.data(), bytes, nullptr, nullptr);
    return out;
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, 0);
    if (_NSGetExecutablePath(path.data(), &size)) return {};
    path.resize(std::strlen(path.c_str()));
    return path;
#else
    char path[4096];
    const ssize_t n = ::readlink("/proc/self/exe", path, sizeof path - 1);
    return n > 0 ? std::string(path, size_t(n)) : std::string();
#endif
}

// Atomically exchanges two existing directories (each name then refers to the other's contents). Returns 0, or
// -1 with errno set. Linux: renameat2 RENAME_EXCHANGE. Windows has no atomic exchange: three renames.
inline int SwapPaths(const char* a, const char* b) {
#if defined(__APPLE__)
    return ::renamex_np(a, b, RENAME_SWAP);
#elif defined(__linux__) && !defined(__ANDROID__)
    return ::renameat2(AT_FDCWD, a, AT_FDCWD, b, RENAME_EXCHANGE);
#elif defined(_WIN32)
    // Three renames through a temporary name, as near to atomic as Windows allows: a crash between them leaves
    // both folders intact under one of the three names.
    auto wide = [](const char* u) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, u, -1, nullptr, 0);
        std::wstring w(size_t(n > 0 ? n - 1 : 0), L'\0');
        if (n > 1) MultiByteToWideChar(CP_UTF8, 0, u, -1, w.data(), n);
        return w;
    };
    const std::wstring wa = wide(a), wb = wide(b), wt = wa + L".swap";
    if (!MoveFileExW(wb.c_str(), wt.c_str(), 0)) { errno = EACCES; return -1; }
    if (!MoveFileExW(wa.c_str(), wb.c_str(), 0)) { MoveFileExW(wt.c_str(), wb.c_str(), 0); errno = EACCES; return -1; }
    if (!MoveFileExW(wt.c_str(), wa.c_str(), 0)) { errno = EACCES; return -1; }
    return 0;
#else
    (void)a; (void)b;
    errno = ENOTSUP;
    return -1;
#endif
}

// Fills `bytes` bytes at `dst` with a repeating four-byte pattern.
inline void FillPattern4(void* dst, const void* pattern, size_t bytes) {
    uint32_t v; std::memcpy(&v, pattern, 4);
    auto* d = static_cast<unsigned char*>(dst);
    size_t i = 0;
    for (; i + 4 <= bytes; i += 4) std::memcpy(d + i, &v, 4);
    std::memcpy(d + i, &v, bytes - i);
}

// Copies file `from` to the new file `to` (which must not exist), sharing the data blocks where the
// filesystem can (Btrfs/XFS reflink; ReFS block cloning is not used) and copying them otherwise. Returns true on success.
inline bool CloneFile(const char* from, const char* to) {
#if defined(_WIN32)
    return CopyFileA(from, to, TRUE) != 0;
#elif defined(__APPLE__)
    return ::copyfile(from, to, nullptr, COPYFILE_DATA | COPYFILE_CLONE | COPYFILE_EXCL) == 0;
#else
    const int in = ::open(from, O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    const int out = ::open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out < 0) { ::close(in); return false; }
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
    bool ok = true;
    char buf[65536];
    for (;;) {
        const ssize_t r = ::read(in, buf, sizeof buf);
        if (r == 0) break;
        if (r < 0) { ok = false; break; }
        ssize_t off = 0;
        while (off < r) {
            const ssize_t w = ::write(out, buf + off, size_t(r - off));
            if (w <= 0) { ok = false; break; }
            off += w;
        }
        if (!ok) break;
    }
#else
    bool ok = ::ioctl(out, FICLONE, in) == 0;
    if (!ok) {
        struct stat st{};
        ok = ::fstat(in, &st) == 0;
        for (off_t left = st.st_size; ok && left > 0;) {
            const ssize_t n = ::copy_file_range(in, nullptr, out, nullptr, size_t(left), 0);
            if (n <= 0) ok = false; else left -= n;
        }
    }
#endif
    ::close(in);
    if (::close(out) != 0) ok = false;
    if (!ok) ::unlink(to);
    return ok;
#endif
}

// The pause in a spin-wait loop: arm64's isb (real pipeline backoff on Apple Silicon, where yield is a NOP), x86's pause.
inline void CpuRelax() {
#if defined(__aarch64__) || defined(_M_ARM64)
    __asm__ volatile("isb");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(_M_X64)
    _mm_pause();
#endif
}

} // namespace host
