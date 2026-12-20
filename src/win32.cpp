#include "linvx/win32.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fnmatch.h>
#include <malloc.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <unistd.h>

extern char** environ;

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using BOOL = int;
using DWORD = std::uint32_t;
using HANDLE = void*;

constexpr BOOL kTrue = 1;
constexpr BOOL kFalse = 0;
constexpr DWORD kErrorSuccess = 0;
constexpr DWORD kErrorInvalidParameter = 87;
constexpr DWORD kErrorInsufficientBuffer = 122;
constexpr DWORD kErrorInvalidHandle = 6;
constexpr DWORD kErrorModNotFound = 126;
constexpr DWORD kErrorProcNotFound = 127;

thread_local DWORD g_lastError = 0;

void syncTebLastError(DWORD error) {
    if (auto* teb = currentTeb(); teb != nullptr) {
        teb->lastErrorValue = error;
    }
}
void setError(DWORD error) {
    g_lastError = error;
    syncTebLastError(error);
}
void setErrorFromErrno() {
    setError(static_cast<DWORD>(errno == 0 ? 1 : errno));
}

struct PthreadMutexLock {
    pthread_mutex_t* mutex;
    explicit PthreadMutexLock(pthread_mutex_t* m) : mutex(m) { pthread_mutex_lock(mutex); }
    ~PthreadMutexLock() { pthread_mutex_unlock(mutex); }
    PthreadMutexLock(const PthreadMutexLock&) = delete;
    PthreadMutexLock& operator=(const PthreadMutexLock&) = delete;
};

// Sharded open-addressed pointer set. Used for handle validation and the
// title allocation registry: O(1) average lookups with no per-entry runtime
// allocation, and spinlock shards so unrelated threads do not serialize.
template <std::size_t kShards>
class ShardedPointerSet {
    static_assert(kShards != 0 && (kShards & (kShards - 1)) == 0,
                  "shard count must be a power of two");

    struct alignas(64) Shard {
        std::atomic<std::uint32_t> lock{0};
        std::vector<void*> slots;
        std::size_t size = 0;
        std::size_t filled = 0; // live entries + tombstones
    };

    static void* tombstone() {
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
    }

    static std::uint32_t hashPtr(const void* ptr) {
        std::uint32_t x = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ptr));
        x ^= x >> 16;
        x *= 0x7feb352du;
        x ^= x >> 15;
        x *= 0x846ca68bu;
        x ^= x >> 16;
        return x;
    }

    static void acquire(Shard& shard) {
        while (shard.lock.exchange(1, std::memory_order_acquire) != 0) {
            while (shard.lock.load(std::memory_order_relaxed) != 0) {
                __asm__ volatile("pause");
            }
        }
    }
    static void release(Shard& shard) {
        shard.lock.store(0, std::memory_order_release);
    }

    static void rehashLocked(Shard& shard, std::size_t capacity) {
        std::vector<void*> next(capacity, nullptr);
        const std::size_t mask = capacity - 1;
        for (void* key : shard.slots) {
            if (key == nullptr || key == tombstone()) {
                continue;
            }
            std::size_t index = hashPtr(key) & mask;
            while (next[index] != nullptr) {
                index = (index + 1) & mask;
            }
            next[index] = key;
        }
        shard.slots.swap(next);
        shard.filled = shard.size;
    }

    static std::size_t nextCapacity(std::size_t entries) {
        std::size_t capacity = 256;
        while (capacity < entries * 2) {
            capacity <<= 1;
        }
        return capacity;
    }

public:
    bool insert(void* ptr) {
        if (ptr == nullptr) {
            return false;
        }
        const std::uint32_t hash = hashPtr(ptr);
        Shard& shard = shards_[(hash >> 16) & (kShards - 1)];
        acquire(shard);
        if (shard.slots.empty()) {
            rehashLocked(shard, 256);
        } else if ((shard.filled + 1) * 10 >= shard.slots.size() * 7) {
            rehashLocked(shard, nextCapacity(shard.size + 1));
        }
        const std::size_t mask = shard.slots.size() - 1;
        std::size_t index = hash & mask;
        std::size_t firstTombstone = static_cast<std::size_t>(-1);
        for (;;) {
            void* key = shard.slots[index];
            if (key == ptr) {
                release(shard);
                return false;
            }
            if (key == nullptr) {
                if (firstTombstone != static_cast<std::size_t>(-1)) {
                    shard.slots[firstTombstone] = ptr;
                } else {
                    shard.slots[index] = ptr;
                    ++shard.filled;
                }
                ++shard.size;
                release(shard);
                return true;
            }
            if (key == tombstone() && firstTombstone == static_cast<std::size_t>(-1)) {
                firstTombstone = index;
            }
            index = (index + 1) & mask;
        }
    }

    bool erase(void* ptr) {
        if (ptr == nullptr) {
            return false;
        }
        const std::uint32_t hash = hashPtr(ptr);
        Shard& shard = shards_[(hash >> 16) & (kShards - 1)];
        acquire(shard);
        if (shard.slots.empty()) {
            release(shard);
            return false;
        }
        const std::size_t mask = shard.slots.size() - 1;
        std::size_t index = hash & mask;
        for (;;) {
            void* key = shard.slots[index];
            if (key == nullptr) {
                release(shard);
                return false;
            }
            if (key == ptr) {
                shard.slots[index] = tombstone();
                --shard.size;
                release(shard);
                return true;
            }
            index = (index + 1) & mask;
        }
    }

    bool contains(void* ptr) {
        if (ptr == nullptr) {
            return false;
        }
        const std::uint32_t hash = hashPtr(ptr);
        Shard& shard = shards_[(hash >> 16) & (kShards - 1)];
        acquire(shard);
        if (shard.slots.empty()) {
            release(shard);
            return false;
        }
        const std::size_t mask = shard.slots.size() - 1;
        std::size_t index = hash & mask;
        for (;;) {
            void* key = shard.slots[index];
            if (key == nullptr) {
                release(shard);
                return false;
            }
            if (key == ptr) {
                release(shard);
                return true;
            }
            index = (index + 1) & mask;
        }
    }

private:
    Shard shards_[kShards]{};
};

using HandleSet = ShardedPointerSet<16>;

[[nodiscard]] std::size_t alignUp(std::size_t value, std::size_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string basenameLower(std::string_view path) {
    const std::size_t slash = path.find_last_of("/\\");
    return lower(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

Context g_ctx;
std::mutex g_mu;

bool traceApiEnabled() {
    static const bool enabled = std::getenv("LINVX_TRACE") != nullptr;
    return enabled;
}

#ifdef LINVX_FREEZE_DIAGNOSTICS
bool threadTraceEnabled() {
    static const bool enabled = std::getenv("LINVX_TRACE_THREADS") != nullptr;
    return enabled;
}
#endif

std::unordered_map<std::string, std::uintptr_t> g_pseudoByName;
std::unordered_map<std::uintptr_t, std::string> g_nameByPseudo;
int g_pseudoNext = 1;

// --- UTF-16 <-> UTF-8 / Latin-1 helpers (Win32 WCHAR is 16-bit) -------------

std::string wideToUtf8(const std::u16string& in) {
    std::string out;
    const auto appendCp = [&](std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        }
    };
    for (std::size_t i = 0; i < in.size(); ++i) {
        std::uint32_t unit = in[i];
        if (unit >= 0xd800 && unit <= 0xdbff && i + 1 < in.size() && in[i + 1] >= 0xdc00 &&
            in[i + 1] <= 0xdfff) {
            unit = 0x10000 + ((unit - 0xd800) << 10) + (static_cast<std::uint32_t>(in[++i]) - 0xdc00);
        }
        appendCp(unit);
    }
    return out;
}

std::u16string utf8ToWide(const std::string& in) {
    std::u16string out;
    const auto appendCp = [&](std::uint32_t cp) {
        if (cp < 0x10000) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xd800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xdc00 + (cp & 0x3ff)));
        }
    };
    for (std::size_t i = 0; i < in.size();) {
        const auto c = static_cast<unsigned char>(in[i]);
        std::uint32_t cp = 0;
        std::size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xe0) == 0xc0 && i + 1 < in.size()) {
            cp = ((c & 0x1f) << 6) | (static_cast<unsigned char>(in[i + 1]) & 0x3f);
            len = 2;
        } else if ((c & 0xf0) == 0xe0 && i + 2 < in.size()) {
            cp = ((c & 0x0f) << 12) | ((static_cast<unsigned char>(in[i + 1]) & 0x3f) << 6) |
                 (static_cast<unsigned char>(in[i + 2]) & 0x3f);
            len = 3;
        } else if ((c & 0xf8) == 0xf0 && i + 3 < in.size()) {
            cp = ((c & 0x07) << 18) | ((static_cast<unsigned char>(in[i + 1]) & 0x3f) << 12) |
                 ((static_cast<unsigned char>(in[i + 2]) & 0x3f) << 6) |
                 (static_cast<unsigned char>(in[i + 3]) & 0x3f);
            len = 4;
        }
        appendCp(cp);
        i += len;
    }
    return out;
}

std::string wideToAnsi(const std::u16string& in, DWORD codePage) {
    if (codePage == 65001) {
        return wideToUtf8(in);
    }
    std::string out;
    out.reserve(in.size());
    for (char16_t unit : in) {
        out.push_back(unit <= 0xff ? static_cast<char>(unit) : '?');
    }
    return out;
}

std::u16string ansiToWide(const std::string& in, DWORD codePage) {
    if (codePage == 65001) {
        return utf8ToWide(in);
    }
    std::u16string out;
    for (unsigned char c : in) {
        out.push_back(c);
    }
    return out;
}

std::u16string toWidePtr(const std::uint16_t* text) {
    if (text == nullptr) {
        return {};
    }
    return {reinterpret_cast<const char16_t*>(text)};
}

std::string toUtf8Ptr(const std::uint16_t* text) { return wideToUtf8(toWidePtr(text)); }

std::string toAsciiPtr(const char* text) { return text == nullptr ? std::string{} : std::string{text}; }

// --- paths ------------------------------------------------------------------

// Returned paths use Windows separators: title code searches for '\\'
// (e.g. wcsrchr(path, '\\')) and our own winPathToLinux maps a leading
// backslash back to the same absolute Linux path.
std::string toWinSlashes(std::string text) {
    std::replace(text.begin(), text.end(), '/', '\\');
    return text;
}

// Windows filesystems are case-insensitive; Linux is not. Resolve each
// path component against the on-disk name (case-insensitive match) so
// e.g. "common\text\AMERICAN.GXT" opens "common/text/american.gxt".
// Components that do not exist yet keep their original spelling (the
// file is presumably being created).
std::string resolveCaseInsensitive(const std::string& path) {
    if (path.empty()) {
        return path;
    }
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0) {
        return path; // exact match
    }
    const auto eqIgnoreCase = [](const std::string& a, const std::string& b) {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto ca = static_cast<unsigned char>(a[i]);
            const auto cb = static_cast<unsigned char>(b[i]);
            if (std::tolower(ca) != std::tolower(cb)) {
                return false;
            }
        }
        return true;
    };
    const bool absolute = path.front() == '/';
    std::filesystem::path current = absolute ? std::filesystem::path("/") : std::filesystem::path(".");
    bool broken = false;
    std::size_t pos = 0;
    while (pos <= path.size()) {
        const std::size_t slash = path.find('/', pos);
        const std::string component =
            path.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
        pos = slash == std::string::npos ? path.size() + 1 : slash + 1;
        if (component.empty() || component == ".") {
            continue;
        }
        if (broken || component == "..") {
            current /= component;
            broken = broken || component != "..";
            continue;
        }
        const std::filesystem::path candidate = current / component;
        struct stat cst {};
        if (::lstat(candidate.c_str(), &cst) == 0) {
            current = candidate;
            continue;
        }
        std::string matched;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(current, ec)) {
            const std::string name = entry.path().filename().string();
            if (eqIgnoreCase(name, component)) {
                matched = name;
                break;
            }
        }
        current /= matched.empty() ? component : matched;
        if (matched.empty()) {
            broken = true; // nothing below a missing component can resolve
        }
    }
    std::string out = current.string();
    if (!absolute && out.rfind("./", 0) == 0) {
        out.erase(0, 2);
    }
    return out.empty() ? path : out;
}

std::string winPathToLinux(std::string_view input) {
    std::string s(input);
    std::replace(s.begin(), s.end(), '\\', '/');
    const auto stripDrive = [&]() {
        if (s.size() >= 2 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':') {
            s.erase(0, 2);
            while (!s.empty() && s.front() == '/') {
                s.erase(s.begin());
            }
            std::filesystem::path p = g_ctx.exePath.parent_path();
            if (!p.empty()) {
                return (p / s).string();
            }
        }
        return s;
    };
    std::string resolved;
    if (s.size() >= 2 && s[0] == '/' && s[1] == '/') {
        s.erase(0, 2);
        resolved = stripDrive();
    } else {
        resolved = stripDrive();
    }
    return resolveCaseInsensitive(resolved);
}

std::optional<std::string> relativeUnderDirectory(const std::string& path,
                                                  const std::string& directory) {
    if (directory.empty()) {
        return std::nullopt;
    }
    if (path == directory) {
        return std::string();
    }
    std::string prefix = directory;
    if (prefix.back() != '/') {
        prefix.push_back('/');
    }
    if (path.size() > prefix.size() && path.compare(0, prefix.size(), prefix) == 0) {
        return path.substr(prefix.size());
    }
    return std::nullopt;
}

// Return the overlaid host path under <game>/update for a path inside the game
// directory, or empty when no update file overrides it.
std::string overlayCandidateFor(const std::string& linuxPath) {
    if (!g_ctx.updateOverlay || g_ctx.exePath.empty() || linuxPath.empty()) {
        return {};
    }
    std::error_code ec;
    const std::filesystem::path exeDir =
        std::filesystem::absolute(g_ctx.exePath.parent_path(), ec).lexically_normal();
    if (ec || exeDir.empty()) {
        return {};
    }
    const std::filesystem::path base =
        std::filesystem::absolute(std::filesystem::path(linuxPath), ec).lexically_normal();
    if (ec) {
        return {};
    }
    const std::string baseText = base.string();
    std::optional<std::string> relative = relativeUnderDirectory(baseText, exeDir.string());
    if (!relative) {
        // Paths returned by GetFullPathName may have resolved directory symlinks.
        const std::filesystem::path canonicalExe =
            std::filesystem::weakly_canonical(g_ctx.exePath, ec);
        if (!ec) {
            const std::filesystem::path canonicalDir = canonicalExe.parent_path().lexically_normal();
            relative = relativeUnderDirectory(baseText, canonicalDir.string());
        }
    }
    if (!relative || relative->empty()) {
        return {};
    }
    const std::filesystem::path candidate = exeDir / "update" / *relative;
    const std::string resolved = resolveCaseInsensitive(candidate.string());
    struct stat st {};
    if (::stat(resolved.c_str(), &st) == 0) {
        return resolved;
    }
    return {};
}

std::string resolveOverlayPath(const std::string& linuxPath) {
    std::string overlaid = overlayCandidateFor(linuxPath);
    return overlaid.empty() ? linuxPath : overlaid;
}

DWORD copyToBuffer(char* buffer, DWORD bufferSize, const std::string& text, bool includeNull = true) {
    const DWORD needed = static_cast<DWORD>(text.size()) + (includeNull ? 1 : 0);
    if (buffer != nullptr && bufferSize > 0) {
        const std::size_t n = std::min<std::size_t>(text.size(), bufferSize - 1);
        std::memcpy(buffer, text.data(), n);
        buffer[n] = '\0';
    }
    return needed;
}

DWORD copyToWideBuffer(std::uint16_t* buffer, DWORD bufferChars, const std::u16string& text,
                       bool includeNull = true) {
    const DWORD needed = static_cast<DWORD>(text.size()) + (includeNull ? 1 : 0);
    if (buffer != nullptr && bufferChars > 0) {
        const std::size_t n = std::min<std::size_t>(text.size(), bufferChars - 1);
        std::memcpy(buffer, text.data(), n * sizeof(char16_t));
        buffer[n] = 0;
    }
    return needed;
}

// --- file / sync / thread objects ------------------------------------------

struct FileObject {
    int fd = -1;
};
FileObject g_stdIn{0}, g_stdOut{1}, g_stdErr{2};

HandleSet g_fileHandles;
std::unordered_map<void*, std::size_t> g_snapshotIndex;
std::mutex g_handleMu;

std::uint64_t monotonicMs() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec / 1'000'000);
}

struct SyncObject {
    enum class Kind { Event, Mutex, Semaphore, Timer } kind = Kind::Event;
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
    bool signaled = false;
    bool manualReset = false;
    pthread_t owner{};
    bool hasOwner = false;
    int recursion = 0;
    int count = 0;
    int maxCount = 0;
    bool timerArmed = false;
    bool timerManualReset = false;
    std::uint64_t timerDueMs = 0;
    std::int32_t timerPeriodMs = 0;
};
HandleSet g_syncHandles;

SyncObject* makeSync(SyncObject::Kind kind) {
    auto* obj = new SyncObject();
    obj->kind = kind;
    g_syncHandles.insert(obj);
    return obj;
}

struct ThreadObject {
    pthread_t thread{};
    std::atomic<bool> finished{false};
    DWORD exitCode = 259; // STILL_ACTIVE
    std::atomic<bool> suspended{false};
    std::mutex mu;
    std::condition_variable cv;
    bool tidReady = false;
    DWORD tid = 0;
};
HandleSet g_threadHandles;

using ThreadProc = DWORD(WINAPI*)(void*);

struct ThreadStart {
    ThreadProc proc = nullptr;
    void* param = nullptr;
    ThreadObject* object = nullptr;
    std::uintptr_t stackTop = 0;
    std::uintptr_t stackLimit = 0;
};

extern "C" void* threadTrampoline(void* arg) {
    auto* start = static_cast<ThreadStart*>(arg);
    {
        // Publish the real Linux tid for CreateThread and honor
        // CREATE_SUSPENDED before the title code starts running.
        std::unique_lock lock(start->object->mu);
        start->object->tid = static_cast<DWORD>(::syscall(SYS_gettid));
        start->object->tidReady = true;
        start->object->cv.notify_all();
        start->object->cv.wait(lock, [&] { return !start->object->suspended.load(); });
    }
    // Alternate signal stack for this thread (fault handler must survive a
    // corrupted title stack). Leaked for the thread's lifetime.
    if (void* alt = ::mmap(nullptr, 64 * 1024, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        alt != MAP_FAILED) {
        stack_t ss{};
        ss.ss_sp = alt;
        ss.ss_size = 64 * 1024;
        ::sigaltstack(&ss, nullptr);
    }
    Teb32* teb = beginWinThreadWithStack(start->stackTop, start->stackLimit);
    const auto entry = reinterpret_cast<void*>(start->proc);
    const DWORD rc = entry != nullptr ? callThreadProc(entry, start->param) : 0;
    start->object->exitCode = rc;
    start->object->finished = true;
    delete start;
    endWinThread(teb);
    return nullptr;
}

void destroySync(SyncObject* obj) {
    pthread_mutex_destroy(&obj->mutex);
    pthread_cond_destroy(&obj->cond);
    delete obj;
}

// Non-blocking acquire attempt with Win32 semantics. Caller holds no lock.
bool tryAcquire(SyncObject* obj) {
    PthreadMutexLock lock(&obj->mutex);
    switch (obj->kind) {
    case SyncObject::Kind::Event:
        return obj->signaled;
    case SyncObject::Kind::Semaphore:
        if (obj->count > 0) {
            --obj->count;
            obj->signaled = obj->count > 0;
            return true;
        }
        return false;
    case SyncObject::Kind::Mutex:
        if (!obj->hasOwner) {
            obj->hasOwner = true;
            obj->owner = pthread_self();
            obj->recursion = 1;
            obj->signaled = false;
            return true;
        }
        if (pthread_equal(obj->owner, pthread_self())) {
            ++obj->recursion;
            return true;
        }
        return false;
    }
    return false;
}

bool syncReady(SyncObject* obj) {
    PthreadMutexLock lock(&obj->mutex);
    switch (obj->kind) {
    case SyncObject::Kind::Event:
        return obj->signaled;
    case SyncObject::Kind::Semaphore:
        return obj->count > 0;
    case SyncObject::Kind::Mutex:
        return !obj->hasOwner || pthread_equal(obj->owner, pthread_self());
    case SyncObject::Kind::Timer:
        return obj->timerArmed && monotonicMs() >= obj->timerDueMs;
    }
    return false;
}

DWORD waitSync(SyncObject* obj, DWORD timeoutMs) {
    const bool finite = timeoutMs != 0xffffffffu;
    const std::uint64_t deadline = finite ? monotonicMs() + timeoutMs : 0;
    PthreadMutexLock lock(&obj->mutex);
    for (;;) {
        bool ready = false;
        switch (obj->kind) {
        case SyncObject::Kind::Event:
            if (obj->signaled) {
                ready = true;
                if (!obj->manualReset) {
                    obj->signaled = false; // auto-reset event consumed
                }
            }
            break;
        case SyncObject::Kind::Semaphore:
            if (obj->count > 0) {
                --obj->count;
                obj->signaled = obj->count > 0;
                ready = true;
            }
            break;
        case SyncObject::Kind::Mutex:
            if (!obj->hasOwner || pthread_equal(obj->owner, pthread_self())) {
                if (!obj->hasOwner) {
                    obj->hasOwner = true;
                    obj->owner = pthread_self();
                    obj->recursion = 1;
                    obj->signaled = false;
                } else {
                    ++obj->recursion;
                }
                ready = true;
            }
            break;
        case SyncObject::Kind::Timer:
            if (obj->timerArmed && monotonicMs() >= obj->timerDueMs) {
                obj->signaled = true;
                if (!obj->timerManualReset) {
                    obj->timerArmed = false;
                } else if (obj->timerPeriodMs > 0) {
                    obj->timerDueMs = monotonicMs() +
                                      static_cast<std::uint64_t>(obj->timerPeriodMs);
                }
                ready = true;
            }
            break;
        }
        if (ready) {
            return 0; // WAIT_OBJECT_0
        }
        if (timeoutMs == 0) {
            return 258; // WAIT_TIMEOUT
        }
        const std::uint64_t now = monotonicMs();
        if (finite && now >= deadline) {
            return 258; // WAIT_TIMEOUT
        }
        bool timedWait = finite;
        std::uint64_t waitMs = finite ? deadline - now : 0;
        if (obj->kind == SyncObject::Kind::Timer && obj->timerArmed) {
            const std::uint64_t timerNow = monotonicMs();
            const std::uint64_t remain =
                obj->timerDueMs > timerNow ? obj->timerDueMs - timerNow : 0;
            if (!timedWait || remain < waitMs) {
                waitMs = remain;
                timedWait = true;
            }
        }
        if (timedWait) {
            struct timespec wake {};
            clock_gettime(CLOCK_REALTIME, &wake);
            wake.tv_sec += static_cast<time_t>(waitMs / 1000);
            wake.tv_nsec += static_cast<long>(waitMs % 1000) * 1'000'000L;
            if (wake.tv_nsec >= 1'000'000'000L) {
                wake.tv_sec += 1;
                wake.tv_nsec -= 1'000'000'000L;
            }
            (void)pthread_cond_timedwait(&obj->cond, &obj->mutex, &wake);
        } else {
            pthread_cond_wait(&obj->cond, &obj->mutex);
        }
    }
}

bool isRegistered(HandleSet& set, void* handle) {
    return set.contains(handle);
}

// --- TLS (pthread keys, one per Windows TLS index) ---------------------------

constexpr std::size_t kTlsSlots = 108;
pthread_key_t g_tlsKeys[kTlsSlots]{};
bool g_tlsUsed[kTlsSlots]{};
std::once_flag g_tlsOnce;

void initTlsKeys() {
    for (std::size_t i = 0; i < kTlsSlots; ++i) {
        pthread_key_create(&g_tlsKeys[i], nullptr);
    }
}

// --- critical sections (side table: the Win32 struct stays 24 bytes) --------

struct WinCriticalSection {
    void* debug = nullptr;
    std::int32_t lockCount = 0;
    std::int32_t recursionCount = 0;
    void* owningThread = nullptr;
    void* lockSemaphore = nullptr;
    std::uintptr_t spinCount = 0;
};
static_assert(sizeof(WinCriticalSection) == 24);

// Windows CRITICAL_SECTION semantics: recursion is owned by a thread, but
// LeaveCriticalSection does not verify the caller. Some title code hands a
// critical section off by entering on one thread and leaving on another, so a
// pthread recursive mutex (which returns EPERM for a non-owner unlock and stays
// locked) deadlocks. Keep an explicit Windows-shaped state instead.
struct CritSecState {
    // Keep the original, proven pthread mutex/condvar semantics for ownership
    // handoff and blocking waits. The fast path avoids the global map lookup by
    // caching the state pointer per-thread without touching guest memory.
    pthread_mutex_t guard = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
    std::atomic<std::uint32_t> ownerTid{0};
    std::atomic<std::uint32_t> depth{0};
    std::atomic<std::uint32_t> locked{0};
#ifdef LINVX_FREEZE_DIAGNOSTICS
    std::uintptr_t csAddress = 0;
#endif
};
std::unordered_map<void*, std::shared_ptr<CritSecState>> g_critSecs;
std::atomic<std::uint64_t> g_critEpoch{1};
struct CritStateCacheEntry {
    void* cs = nullptr;
    CritSecState* state = nullptr;
    std::uint64_t epoch = 0;
};
thread_local CritStateCacheEntry g_critStateCache;

#ifdef LINVX_FREEZE_DIAGNOSTICS
constexpr int kMaxTrackedCritStates = 65536;
CritSecState* g_trackedCritStates[kMaxTrackedCritStates]{};
std::atomic<int> g_trackedCritCount{0};
std::atomic<int> g_trackedCritOverflow{0};

void recordCritEvent(void* cs, std::uint32_t op, std::uint32_t depth,
                     const CritSecState* state);
#define LINVX_CRIT_EVENT(...) recordCritEvent(__VA_ARGS__)
#else
#define LINVX_CRIT_EVENT(...) ((void)0)
#endif

CritSecState* critState(void* cs, bool create) {
    if (cs == nullptr) {
        return nullptr;
    }
    // Per-thread last-used cache avoids the global map/mutex on the hot
    // Enter/Leave path. DeleteCriticalSection bumps the epoch so stale cache
    // pointers are ignored rather than dereferenced.
    const std::uint64_t epoch = g_critEpoch.load(std::memory_order_acquire);
    if (g_critStateCache.cs == cs && g_critStateCache.state != nullptr &&
        g_critStateCache.epoch == epoch) {
        return g_critStateCache.state;
    }
    const auto cacheState = [&](CritSecState* state) {
        g_critStateCache.cs = cs;
        g_critStateCache.state = state;
        g_critStateCache.epoch = g_critEpoch.load(std::memory_order_acquire);
        return state;
    };
    std::lock_guard lock(g_mu);
    if (auto it = g_critSecs.find(cs); it != g_critSecs.end()) {
        return cacheState(it->second.get());
    }
    if (!create) {
        return nullptr;
    }
#ifdef LINVX_FREEZE_DIAGNOSTICS
    // Keep all states alive so a signal-handler snapshot can read them
    // without locking; critical sections are few and long-lived.
    auto* raw = new CritSecState();
    raw->csAddress = reinterpret_cast<std::uintptr_t>(cs);
    const int slot = g_trackedCritCount.load(std::memory_order_relaxed);
    if (slot < kMaxTrackedCritStates) {
        g_trackedCritStates[slot] = raw;
        g_trackedCritCount.store(slot + 1, std::memory_order_release);
    } else {
        g_trackedCritOverflow.fetch_add(1, std::memory_order_relaxed);
    }
    auto state = std::shared_ptr<CritSecState>(raw, [](CritSecState*) {});
#else
    auto state = std::make_shared<CritSecState>();
    CritSecState* raw = state.get();
#endif
    g_critSecs.emplace(cs, state);
    LINVX_CRIT_EVENT(cs, 7, 0, raw);
    return cacheState(raw);
}

#ifdef LINVX_FREEZE_DIAGNOSTICS
int snapshotHeldCriticalSectionsImpl(HeldCritSection* out, int maxCount) {
    if (out == nullptr || maxCount <= 0) {
        return 0;
    }
    const int total = g_trackedCritCount.load(std::memory_order_acquire);
    int count = 0;
    for (int i = 0; i < total && count < maxCount; ++i) {
        CritSecState* state = g_trackedCritStates[i];
        if (state == nullptr) {
            continue;
        }
        const std::uint32_t depth = state->depth.load(std::memory_order_relaxed);
        if (depth == 0) {
            continue;
        }
        out[count].cs = state->csAddress;
        out[count].ownerTid = state->ownerTid.load(std::memory_order_relaxed);
        out[count].depth = depth;
        ++count;
    }
    return count;
}

std::uint32_t critMutexLock(const CritSecState* state) {
    return state->locked.load(std::memory_order_relaxed);
}
std::uint32_t critMutexRecursion(const CritSecState* state) {
    return state->depth.load(std::memory_order_relaxed);
}
std::uint32_t critMutexOwner(const CritSecState* state) {
    return state->ownerTid.load(std::memory_order_relaxed);
}
std::uint32_t critMutexKind(const CritSecState*) { return 1; }

int snapshotCritSecDebugImpl(CritSecDebugInfo* out, int maxCount) {
    if (out == nullptr || maxCount <= 0) {
        return 0;
    }
    const int total = g_trackedCritCount.load(std::memory_order_acquire);
    int count = 0;
    for (int i = 0; i < total && count < maxCount; ++i) {
        CritSecState* state = g_trackedCritStates[i];
        if (state == nullptr) {
            continue;
        }
        const std::uint32_t depth = state->depth.load(std::memory_order_relaxed);
        const std::uint32_t lock = critMutexLock(state);
        const std::uint32_t owner = critMutexOwner(state);
        if (depth == 0 && lock == 0 && owner == 0 &&
            state->csAddress != static_cast<std::uintptr_t>(0x17a2748u)) {
            continue;
        }
        out[count].cs = state->csAddress;
        out[count].state = reinterpret_cast<std::uintptr_t>(state);
        out[count].lock = lock;
        out[count].recursion = critMutexRecursion(state);
        out[count].mutexOwner = owner;
        out[count].kind = critMutexKind(state);
        out[count].ownerTid = state->ownerTid.load(std::memory_order_relaxed);
        out[count].depth = depth;
        ++count;
    }
    return count;
}

// Lock-free event ring for the critical section that has deadlocked in game
// runs. Written from Enter/Leave/Try/Delete and dumped from the signal handler.
struct CritEventSlot {
    std::atomic<std::uint32_t> seq{0};
    std::uint32_t cs = 0;
    std::uint32_t tid = 0;
    std::uint32_t op = 0;
    std::uint32_t depth = 0;
    std::uint32_t lock = 0;
    std::uint32_t owner = 0;
    std::uint32_t state = 0;
    std::uint32_t gret = 0;
};
constexpr int kCritEventSlots = 1024;
CritEventSlot g_critEventSlots[kCritEventSlots];
std::atomic<std::uint32_t> g_critEventSeq{0};

extern "C" std::uint32_t linvx_title_return_address();

void recordCritEvent(void* cs, std::uint32_t op, std::uint32_t depth,
                     const CritSecState* state) {
    if (reinterpret_cast<std::uintptr_t>(cs) != static_cast<std::uintptr_t>(0x17a2748u)) {
        return;
    }
    const std::uint32_t seq = g_critEventSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    CritEventSlot& slot = g_critEventSlots[seq & (kCritEventSlots - 1)];
    slot.cs = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(cs));
    slot.tid = static_cast<std::uint32_t>(::syscall(SYS_gettid));
    slot.op = op;
    slot.depth = depth;
    slot.lock = state != nullptr ? critMutexLock(state) : 0;
    slot.owner = state != nullptr ? critMutexOwner(state) : 0;
    slot.state = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(state));
    slot.gret = linvx_title_return_address();
    slot.seq.store(seq, std::memory_order_release);
}

int snapshotCritEventsImpl(CritEventInfo* out, int maxCount) {
    if (out == nullptr || maxCount <= 0) {
        return 0;
    }
    const std::uint32_t end = g_critEventSeq.load(std::memory_order_acquire);
    std::uint32_t available = end < static_cast<std::uint32_t>(kCritEventSlots)
                                  ? end
                                  : static_cast<std::uint32_t>(kCritEventSlots);
    if (available > static_cast<std::uint32_t>(maxCount)) {
        available = static_cast<std::uint32_t>(maxCount);
    }
    int count = 0;
    for (std::uint32_t i = 0; i < available; ++i) {
        const std::uint32_t want = end - available + i;
        if (want == 0) {
            continue;
        }
        const CritEventSlot& slot = g_critEventSlots[want & (kCritEventSlots - 1)];
        if (slot.seq.load(std::memory_order_acquire) != want) {
            continue;
        }
        out[count].seq = want;
        out[count].cs = slot.cs;
        out[count].tid = slot.tid;
        out[count].op = slot.op;
        out[count].depth = slot.depth;
        out[count].lock = slot.lock;
        out[count].owner = slot.owner;
        out[count].state = slot.state;
        out[count].gret = slot.gret;
        ++count;
    }
    return count;
}
#endif // LINVX_FREEZE_DIAGNOSTICS

// --- virtual memory bookkeeping ----------------------------------------------

std::unordered_map<void*, std::size_t> g_allocations;

int protectionToProt(DWORD protection) {
    switch (protection & 0xffu) {
    case 0x01: return PROT_NONE;                    // PAGE_NOACCESS
    case 0x02: return PROT_READ;                    // PAGE_READONLY
    case 0x04: return PROT_READ | PROT_WRITE;       // PAGE_READWRITE
    case 0x08: return PROT_READ | PROT_WRITE;       // PAGE_WRITECOPY
    case 0x10: return PROT_EXEC;                    // PAGE_EXECUTE
    case 0x20: return PROT_READ | PROT_EXEC;        // PAGE_EXECUTE_READ
    case 0x40: return PROT_READ | PROT_WRITE | PROT_EXEC; // PAGE_EXECUTE_READWRITE
    case 0x80: return PROT_READ | PROT_EXEC;        // PAGE_EXECUTE_WRITECOPY
    default: return PROT_READ | PROT_WRITE;
    }
}

DWORD protToProtection(int prot) {
    if (prot == PROT_NONE) return 0x01;
    if (prot == (PROT_READ | PROT_WRITE | PROT_EXEC)) return 0x40;
    if (prot == (PROT_READ | PROT_EXEC)) return 0x20;
    if (prot == (PROT_READ | PROT_WRITE)) return 0x04;
    if (prot == PROT_READ) return 0x02;
    if (prot == PROT_EXEC) return 0x10;
    if (prot == PROT_WRITE) return 0x04;
    if (prot == (PROT_WRITE | PROT_EXEC)) return 0x40;
    return 0x01;
}

int linuxProtectionAt(std::uintptr_t address) {
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        unsigned long start = 0;
        unsigned long end = 0;
        char perms[8]{};
        if (std::sscanf(line.c_str(), "%lx-%lx %7s", &start, &end, perms) != 3) {
            continue;
        }
        if (address < start || address >= end) {
            continue;
        }
        int prot = 0;
        if (perms[0] == 'r') prot |= PROT_READ;
        if (perms[1] == 'w') prot |= PROT_WRITE;
        if (perms[2] == 'x') prot |= PROT_EXEC;
        return prot;
    }
    return PROT_NONE;
}

// --- time helpers -------------------------------------------------------------

std::uint64_t fileTimeFromUnix(std::int64_t unixSeconds) {
    return static_cast<std::uint64_t>(unixSeconds + 11644473600LL) * 10'000'000ULL;
}

struct WinSystemTime {
    std::uint16_t year, month, dayOfWeek, day, hour, minute, second, milliseconds;
};

void fillSystemTime(const std::tm& tm, WinSystemTime& out, bool local) {
    out.year = static_cast<std::uint16_t>(tm.tm_year + 1900);
    out.month = static_cast<std::uint16_t>(tm.tm_mon + 1);
    out.dayOfWeek = static_cast<std::uint16_t>(tm.tm_wday);
    out.day = static_cast<std::uint16_t>(tm.tm_mday);
    out.hour = static_cast<std::uint16_t>(tm.tm_hour);
    out.minute = static_cast<std::uint16_t>(tm.tm_min);
    out.second = static_cast<std::uint16_t>(tm.tm_sec);
    out.milliseconds = 0;
    (void)local;
}

// --- kernel32 implementations -------------------------------------------------

extern "C" DWORD WINAPI GetTickCount() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<DWORD>((ts.tv_sec * 1000LL + ts.tv_nsec / 1'000'000) & 0xffffffffLL);
}

extern "C" BOOL WINAPI QueryPerformanceFrequency(std::int64_t* frequency) {
    if (frequency == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    *frequency = 1'000'000'000LL;
    return kTrue;
}

extern "C" BOOL WINAPI QueryPerformanceCounter(std::int64_t* counter) {
    if (counter == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    *counter = ts.tv_sec * 1'000'000'000LL + ts.tv_nsec;
    return kTrue;
}

extern "C" std::int32_t WINAPI NtQueryPerformanceCounter(std::int64_t* counter,
                                                         std::int64_t* frequency) {
    if (counter != nullptr) {
        struct timespec ts {};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        *counter = ts.tv_sec * 1'000'000'000LL + ts.tv_nsec;
    }
    if (frequency != nullptr) {
        *frequency = 1'000'000'000LL;
    }
    return 0; // STATUS_SUCCESS
}

extern "C" void WINAPI Sleep(DWORD milliseconds) {
    if (milliseconds == 0) {
        sched_yield();
        return;
    }
    struct timespec ts {static_cast<time_t>(milliseconds / 1000),
                        static_cast<long>(milliseconds % 1000) * 1'000'000};
    nanosleep(&ts, nullptr);
}

extern "C" DWORD WINAPI GetCurrentProcessId() { return static_cast<DWORD>(::getpid()); }

extern "C" DWORD WINAPI GetCurrentThreadId() {
    if (auto* teb = currentTeb(); teb != nullptr && teb->clientId.uniqueThread != 0) {
        return teb->clientId.uniqueThread;
    }
    return static_cast<DWORD>(::syscall(SYS_gettid));
}

extern "C" HANDLE WINAPI GetCurrentProcess() { return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(-1)); }
extern "C" HANDLE WINAPI GetCurrentThread() { return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(-2)); }

extern "C" DWORD WINAPI GetLastError() {
    if (auto* teb = currentTeb(); teb != nullptr) {
        return teb->lastErrorValue;
    }
    return g_lastError;
}
extern "C" void WINAPI SetLastError(DWORD error) {
    g_lastError = error;
    syncTebLastError(error);
}

extern "C" [[noreturn]] void WINAPI ExitProcess(DWORD code) {
    std::fflush(nullptr);
    ::_Exit(static_cast<int>(code));
}

extern "C" BOOL WINAPI TerminateProcess(HANDLE, DWORD code) {
    ExitProcess(code);
}

extern "C" void WINAPI OutputDebugStringA(const char* text) {
    if (text != nullptr) {
        std::fprintf(stderr, "%s", text);
    }
}

// --- TLS ---------------------------------------------------------------------

extern "C" DWORD WINAPI TlsAlloc() {
    std::call_once(g_tlsOnce, initTlsKeys);
    std::lock_guard lock(g_mu);
    for (std::size_t i = 0; i < kTlsSlots; ++i) {
        if (!g_tlsUsed[i]) {
            g_tlsUsed[i] = true;
            return static_cast<DWORD>(i);
        }
    }
    setError(8); // ERROR_NOT_ENOUGH_MEMORY
    return 0xffffffffu;
}

extern "C" BOOL WINAPI TlsFree(DWORD index) {
    if (index >= kTlsSlots) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::call_once(g_tlsOnce, initTlsKeys);
    pthread_setspecific(g_tlsKeys[index], nullptr);
    std::lock_guard lock(g_mu);
    g_tlsUsed[index] = false;
    return kTrue;
}

extern "C" BOOL WINAPI TlsSetValue(DWORD index, void* value) {
    if (index >= kTlsSlots) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::call_once(g_tlsOnce, initTlsKeys);
    if (pthread_setspecific(g_tlsKeys[index], value) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    return kTrue;
}

extern "C" void* WINAPI TlsGetValue(DWORD index) {
    if (index >= kTlsSlots) {
        setError(kErrorInvalidParameter);
        return nullptr;
    }
    std::call_once(g_tlsOnce, initTlsKeys);
    void* value = pthread_getspecific(g_tlsKeys[index]);
    return value;
}

// --- fiber local storage (FLS): MSVC CRT thread data lives here ---------------

constexpr std::size_t kFlsSlots = 128;
pthread_key_t g_flsKeys[kFlsSlots]{};
bool g_flsUsed[kFlsSlots]{};
std::once_flag g_flsOnce;

void initFlsKeys() {
    for (std::size_t i = 0; i < kFlsSlots; ++i) {
        pthread_key_create(&g_flsKeys[i], nullptr);
    }
}

extern "C" DWORD WINAPI FlsAlloc(void* callback) {
    (void)callback; // destructor callback is not invoked in this milestone
    std::call_once(g_flsOnce, initFlsKeys);
    std::lock_guard lock(g_mu);
    for (std::size_t i = 0; i < kFlsSlots; ++i) {
        if (!g_flsUsed[i]) {
            g_flsUsed[i] = true;
            return static_cast<DWORD>(i);
        }
    }
    setError(8);
    return 0xffffffffu; // FLS_OUT_OF_INDEXES
}

extern "C" BOOL WINAPI FlsFree(DWORD index) {
    if (index >= kFlsSlots) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::call_once(g_flsOnce, initFlsKeys);
    pthread_setspecific(g_flsKeys[index], nullptr);
    std::lock_guard lock(g_mu);
    g_flsUsed[index] = false;
    return kTrue;
}

extern "C" BOOL WINAPI FlsSetValue(DWORD index, void* value) {
    if (index >= kFlsSlots) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::call_once(g_flsOnce, initFlsKeys);
    if (pthread_setspecific(g_flsKeys[index], value) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    return kTrue;
}

extern "C" void* WINAPI FlsGetValue(DWORD index) {
    if (index >= kFlsSlots) {
        setError(kErrorInvalidParameter);
        return nullptr;
    }
    std::call_once(g_flsOnce, initFlsKeys);
    return pthread_getspecific(g_flsKeys[index]);
}

// --- critical sections --------------------------------------------------------

void initCritSec(void* cs, std::uintptr_t spinCount) {
    auto* section = static_cast<WinCriticalSection*>(cs);
    if (section == nullptr) {
        return;
    }
    *section = WinCriticalSection{};
    // Windows keeps DebugInfo non-null for critical sections initialized on
    // Win7 (real debug block) and Win8+ (sentinel -1). Title code tests the
    // first field to decide whether its inline Lock()/Unlock() should call
    // EnterCriticalSection/LeaveCriticalSection; leaving it NULL makes the
    // check skip locking and corrupt shared allocator state.
    section->debug = reinterpret_cast<void*>(static_cast<std::uintptr_t>(-1));
    section->lockCount = -1;
    section->spinCount = spinCount;
    (void)critState(cs, true);
}

extern "C" BOOL WINAPI InitializeCriticalSection(void* cs) {
    initCritSec(cs, 0);
    return kTrue;
}
extern "C" BOOL WINAPI InitializeCriticalSectionAndSpinCount(void* cs, DWORD spin) {
    initCritSec(cs, spin);
    return kTrue;
}
extern "C" BOOL WINAPI InitializeCriticalSectionEx(void* cs, DWORD spin, DWORD) {
    initCritSec(cs, spin);
    return kTrue;
}

// --- slim reader/writer locks (exclusive semantics, spinlock) -------------------

extern "C" void WINAPI Sleep(DWORD);
extern "C" HANDLE WINAPI CreateSemaphoreA(void*, std::int32_t, std::int32_t, const char*);

extern "C" void WINAPI InitializeSRWLock(void* lock) {
    *static_cast<std::uintptr_t*>(lock) = 0;
}
extern "C" void WINAPI AcquireSRWLockExclusive(volatile std::uintptr_t* lock) {
    while (__sync_lock_test_and_set(lock, 1) != 0) {
        while (*lock != 0) {
            sched_yield();
        }
    }
}
extern "C" void WINAPI ReleaseSRWLockExclusive(volatile std::uintptr_t* lock) {
    __sync_lock_release(lock);
}
extern "C" void WINAPI AcquireSRWLockShared(volatile std::uintptr_t* lock) {
    AcquireSRWLockExclusive(lock);
}
extern "C" void WINAPI ReleaseSRWLockShared(volatile std::uintptr_t* lock) {
    ReleaseSRWLockExclusive(lock);
}
extern "C" BOOL WINAPI SleepConditionVariableSRW(void*, volatile std::uintptr_t* lock, DWORD ms,
                                                  DWORD) {
    ReleaseSRWLockExclusive(lock);
    Sleep(ms);
    AcquireSRWLockExclusive(lock);
    return kTrue;
}
extern "C" void WINAPI WakeConditionVariable(void*) {}
extern "C" void WINAPI WakeAllConditionVariable(void*) {}

extern "C" DWORD WINAPI SleepEx(DWORD milliseconds, BOOL) {
    Sleep(milliseconds);
    return 0; // WAIT_IO_COMPLETION never happens here
}
extern "C" HANDLE WINAPI CreateEventExA(const char*, DWORD flags, DWORD) {
    SyncObject* obj = makeSync(SyncObject::Kind::Event);
    obj->manualReset = (flags & 1u) != 0; // CREATE_EVENT_MANUAL_RESET
    obj->signaled = (flags & 2u) != 0;    // CREATE_EVENT_INITIAL_SET
    return obj;
}
extern "C" HANDLE WINAPI CreateEventExW(const std::uint16_t*, DWORD flags, DWORD) {
    return CreateEventExA(nullptr, flags, 0);
}
extern "C" HANDLE WINAPI CreateSemaphoreExA(void*, std::int32_t initial, std::int32_t maximum,
                                            const char*, DWORD, DWORD) {
    return CreateSemaphoreA(nullptr, initial, maximum, nullptr);
}
extern "C" void WINAPI DeleteCriticalSection(void* cs) {
    LINVX_CRIT_EVENT(cs, 8, 0, nullptr);
    std::lock_guard lock(g_mu);
    g_critSecs.erase(cs);
    g_critEpoch.fetch_add(1, std::memory_order_release);
}
namespace {
std::uint32_t currentLinuxTid() {
    if (auto* teb = currentTeb(); teb != nullptr && teb->clientId.uniqueThread != 0) {
        return static_cast<std::uint32_t>(teb->clientId.uniqueThread);
    }
    return static_cast<std::uint32_t>(::syscall(SYS_gettid));
}
} // namespace

extern "C" void WINAPI EnterCriticalSection(void* cs) {
    CritSecState* raw = critState(cs, true);
    if (raw == nullptr) {
        return;
    }
    const std::uint32_t tid = currentLinuxTid();
    LINVX_CRIT_EVENT(cs, 1, raw->depth.load(std::memory_order_relaxed), raw);
    pthread_mutex_lock(&raw->guard);
    for (;;) {
        if (!raw->locked.load(std::memory_order_relaxed)) {
            raw->locked.store(1, std::memory_order_relaxed);
            raw->ownerTid.store(tid, std::memory_order_relaxed);
            raw->depth.store(1, std::memory_order_relaxed);
            LINVX_CRIT_EVENT(cs, 2, 1, raw);
            break;
        }
        if (raw->ownerTid.load(std::memory_order_relaxed) == tid) {
            const std::uint32_t newDepth = raw->depth.load(std::memory_order_relaxed) + 1;
            raw->depth.store(newDepth, std::memory_order_relaxed);
            LINVX_CRIT_EVENT(cs, 2, newDepth, raw);
            break;
        }
        pthread_cond_wait(&raw->cond, &raw->guard);
    }
    pthread_mutex_unlock(&raw->guard);
}
extern "C" BOOL WINAPI TryEnterCriticalSection(void* cs) {
    CritSecState* raw = critState(cs, true);
    if (raw == nullptr) {
        return kFalse;
    }
    const std::uint32_t tid = currentLinuxTid();
    BOOL result = kFalse;
    pthread_mutex_lock(&raw->guard);
    if (!raw->locked.load(std::memory_order_relaxed)) {
        raw->locked.store(1, std::memory_order_relaxed);
        raw->ownerTid.store(tid, std::memory_order_relaxed);
        raw->depth.store(1, std::memory_order_relaxed);
        LINVX_CRIT_EVENT(cs, 3, 1, raw);
        result = kTrue;
    } else if (raw->ownerTid.load(std::memory_order_relaxed) == tid) {
        const std::uint32_t newDepth = raw->depth.load(std::memory_order_relaxed) + 1;
        raw->depth.store(newDepth, std::memory_order_relaxed);
        LINVX_CRIT_EVENT(cs, 3, newDepth, raw);
        result = kTrue;
    } else {
        LINVX_CRIT_EVENT(cs, 4, raw->depth.load(std::memory_order_relaxed), raw);
    }
    pthread_mutex_unlock(&raw->guard);
    return result;
}
extern "C" void WINAPI LeaveCriticalSection(void* cs) {
    CritSecState* raw = critState(cs, false);
    if (raw == nullptr) {
        return;
    }
    pthread_mutex_lock(&raw->guard);
    const std::uint32_t previous = raw->depth.load(std::memory_order_relaxed);
    LINVX_CRIT_EVENT(cs, 5, previous, raw);
    if (previous > 1) {
        // Windows only decrements the recursion count here, independent of
        // which thread called LeaveCriticalSection.
        raw->depth.store(previous - 1, std::memory_order_relaxed);
    } else if (previous == 1) {
        raw->depth.store(0, std::memory_order_relaxed);
        raw->ownerTid.store(0, std::memory_order_relaxed);
        raw->locked.store(0, std::memory_order_relaxed);
        pthread_cond_signal(&raw->cond);
    }
    LINVX_CRIT_EVENT(cs, 6, raw->depth.load(std::memory_order_relaxed), raw);
    pthread_mutex_unlock(&raw->guard);
}

// --- interlocked --------------------------------------------------------------

extern "C" std::int32_t WINAPI InterlockedCompareExchange(volatile std::int32_t* dest,
                                                          std::int32_t exchange,
                                                          std::int32_t comparand) {
    return __sync_val_compare_and_swap(dest, comparand, exchange);
}
extern "C" std::int32_t WINAPI InterlockedExchange(volatile std::int32_t* dest, std::int32_t value) {
    return __sync_lock_test_and_set(dest, value);
}
extern "C" std::int32_t WINAPI InterlockedExchangeAdd(volatile std::int32_t* dest, std::int32_t value) {
    return __sync_fetch_and_add(dest, value);
}
extern "C" std::int32_t WINAPI InterlockedIncrement(volatile std::int32_t* dest) {
    return __sync_add_and_fetch(dest, 1);
}
extern "C" std::int32_t WINAPI InterlockedDecrement(volatile std::int32_t* dest) {
    return __sync_sub_and_fetch(dest, 1);
}

// --- heap / global / local memory ---------------------------------------------

struct HeapObject {
    std::uint32_t magic = 0x4c56;
};
HeapObject g_processHeap;

extern "C" HANDLE WINAPI GetProcessHeap() { return &g_processHeap; }

extern "C" HANDLE WINAPI HeapCreate(DWORD, std::size_t, std::size_t) { return new HeapObject(); }

extern "C" BOOL WINAPI HeapDestroy(HANDLE heap) {
    if (heap == nullptr || heap == &g_processHeap) {
        return kFalse;
    }
    delete static_cast<HeapObject*>(heap);
    return kTrue;
}

// Registry of title-visible malloc allocations. Freeing a pointer we
// did not hand out (title code sometimes frees stack/bogus pointers on
// error paths) must fail gracefully, not abort inside glibc free().
ShardedPointerSet<64> g_trackedAllocs;

void* trackAlloc(void* ptr) {
    if (ptr != nullptr) {
        g_trackedAllocs.insert(ptr);
    }
    return ptr;
}

bool releaseTracked(void* ptr) {
    return ptr != nullptr && g_trackedAllocs.erase(ptr);
}

bool isTracked(void* ptr) {
    return ptr != nullptr && g_trackedAllocs.contains(ptr);
}

extern "C" void* WINAPI HeapAlloc(HANDLE, DWORD flags, std::size_t bytes) {
    const std::size_t size = bytes == 0 ? 1 : bytes;
    void* out = trackAlloc((flags & 0x00000008u) != 0 // HEAP_ZERO_MEMORY
                               ? std::calloc(1, size)
                               : std::malloc(size));
    if (out == nullptr && traceApiEnabled()) {
        std::fprintf(stderr, "linvx: HeapAlloc(%zu, flags=0x%x) FAILED errno=%d\n", bytes,
                     flags, errno);
    }
    return out;
}

extern "C" void* WINAPI HeapReAlloc(HANDLE, DWORD flags, void* ptr, std::size_t bytes) {
    const std::size_t size = bytes == 0 ? 1 : bytes;
    if (ptr != nullptr && !isTracked(ptr)) {
        setError(kErrorInvalidHandle);
        return nullptr;
    }
    void* out = std::realloc(ptr, size);
    if (out == nullptr) {
        return nullptr;
    }
    if (ptr != nullptr) {
        releaseTracked(ptr);
    }
    trackAlloc(out);
    if ((flags & 0x00000008u) != 0) {
        if (ptr != nullptr) {
            const std::size_t old = malloc_usable_size(out);
            if (size > old) {
                std::memset(static_cast<unsigned char*>(out) + old, 0, size - old);
            }
        } else {
            std::memset(out, 0, size);
        }
    }
    return out;
}

extern "C" BOOL WINAPI HeapFree(HANDLE, DWORD, void* ptr) {
    if (ptr == nullptr) {
        return kTrue;
    }
    if (!releaseTracked(ptr)) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    std::free(ptr);
    return kTrue;
}

extern "C" std::size_t WINAPI HeapSize(HANDLE, DWORD, const void* ptr) {
    return isTracked(const_cast<void*>(ptr)) ? malloc_usable_size(const_cast<void*>(ptr)) : 0;
}

extern "C" BOOL WINAPI HeapSetInformation(HANDLE, DWORD, void*, std::size_t) { return kTrue; }

extern "C" void* WINAPI GlobalAlloc(DWORD flags, std::size_t bytes) {
    const std::size_t size = bytes == 0 ? 1 : bytes;
    return trackAlloc((flags & 0x0040u) != 0 // GMEM_ZEROINIT
                           ? std::calloc(1, size)
                           : std::malloc(size));
}
extern "C" void* WINAPI LocalAlloc(DWORD flags, std::size_t bytes) {
    const std::size_t size = bytes == 0 ? 1 : bytes;
    return trackAlloc((flags & 0x0040u) != 0 // LMEM_ZEROINIT
                           ? std::calloc(1, size)
                           : std::malloc(size));
}
extern "C" void* WINAPI GlobalFree(void* ptr) {
    if (ptr == nullptr) {
        return nullptr;
    }
    if (!releaseTracked(ptr)) {
        setError(kErrorInvalidHandle);
        return ptr; // LocalFree/GlobalFree return the handle on failure
    }
    std::free(ptr);
    return nullptr;
}
extern "C" void* WINAPI LocalFree(void* ptr) {
    return GlobalFree(ptr);
}
extern "C" DWORD WINAPI GlobalFlags(void*) { return 0; }

struct MemoryStatusEx {
    DWORD length = 0;
    DWORD memoryLoad = 0;
    std::uint64_t totalPhys = 0, availPhys = 0, totalPageFile = 0, availPageFile = 0;
    std::uint64_t totalVirtual = 0, availVirtual = 0, availExtendedVirtual = 0;
};

void fillMemoryStatus(MemoryStatusEx& out) {
    struct sysinfo info {};
    ::sysinfo(&info);
    out.memoryLoad = info.totalram ? static_cast<DWORD>(100 - (info.freeram * 100 / info.totalram)) : 0;
    out.totalPhys = info.totalram * info.mem_unit;
    out.availPhys = info.freeram * info.mem_unit;
    out.totalPageFile = (info.totalswap + info.totalram) * info.mem_unit;
    out.availPageFile = (info.freeswap + info.freeram) * info.mem_unit;
    out.totalVirtual = 0xffffffffULL;
    out.availVirtual = out.totalVirtual;
}

extern "C" void WINAPI GlobalMemoryStatusEx(MemoryStatusEx* status) {
    if (status == nullptr) {
        return;
    }
    const DWORD length = status->length;
    *status = MemoryStatusEx{};
    status->length = length == 0 ? sizeof(MemoryStatusEx) : length;
    fillMemoryStatus(*status);
}

struct MemoryStatus {
    DWORD length = 0;
    DWORD memoryLoad = 0;
    DWORD totalPhys = 0, availPhys = 0, totalPageFile = 0, availPageFile = 0;
    DWORD totalVirtual = 0, availVirtual = 0;
};

extern "C" void WINAPI GlobalMemoryStatus(MemoryStatus* status) {
    if (status == nullptr) {
        return;
    }
    MemoryStatusEx full{};
    fillMemoryStatus(full);
    *status = MemoryStatus{};
    status->length = sizeof(MemoryStatus);
    status->memoryLoad = full.memoryLoad;
    status->totalPhys = static_cast<DWORD>(full.totalPhys);
    status->availPhys = static_cast<DWORD>(full.availPhys);
    status->totalPageFile = static_cast<DWORD>(full.totalPageFile);
    status->availPageFile = static_cast<DWORD>(full.availPageFile);
    status->totalVirtual = static_cast<DWORD>(full.totalVirtual);
    status->availVirtual = static_cast<DWORD>(full.availVirtual);
}

// --- virtual memory -------------------------------------------------------------

extern "C" void* WINAPI VirtualAlloc(void* address, std::size_t size, DWORD allocationType,
                                     DWORD protection) {
    const std::size_t rounded = size == 0 ? 4096 : alignUp(size, 4096);
    const bool commit = (allocationType & 0x1000u) != 0; // MEM_COMMIT
    const int prot = commit ? protectionToProt(protection) : PROT_NONE;

    if (address != nullptr && commit) {
        // Committing (part of) an existing reservation: change protection in
        // place and return the exact address, as Windows guarantees.
        bool tracked = false;
        {
            std::lock_guard lock(g_mu);
            for (const auto& [base, length] : g_allocations) {
                const auto start = reinterpret_cast<std::uintptr_t>(base);
                if (reinterpret_cast<std::uintptr_t>(address) >= start &&
                    reinterpret_cast<std::uintptr_t>(address) < start + length) {
                    tracked = true;
                    break;
                }
            }
        }
        if (tracked) {
            const std::uintptr_t page =
                reinterpret_cast<std::uintptr_t>(address) & ~std::uintptr_t{4095};
            const std::size_t length =
                alignUp(rounded + (reinterpret_cast<std::uintptr_t>(address) - page), 4096);
            if (::mprotect(reinterpret_cast<void*>(page), length, prot) != 0) {
                setErrorFromErrno();
                return nullptr;
            }
            return address;
        }
    }

    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    if (address != nullptr) {
        flags |= commit ? MAP_FIXED : MAP_FIXED_NOREPLACE;
    }
    void* mapped = nullptr;
    if (address == nullptr) {
        // Windows' VirtualAlloc returns allocation-granularity (64 KiB)
        // aligned addresses when lpAddress is null. Some callers rely on those
        // address bits, so map with slack and trim it.
        constexpr std::size_t kGranularity = 64 * 1024;
        const std::size_t slack = kGranularity + rounded;
        void* raw = ::mmap(nullptr, slack, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw != MAP_FAILED) {
            const auto rawAddr = reinterpret_cast<std::uintptr_t>(raw);
            const auto alignedAddr = alignUp(rawAddr, kGranularity);
            const std::size_t prefix = alignedAddr - rawAddr;
            if (prefix != 0) {
                ::munmap(raw, prefix);
            }
            const std::size_t suffix = slack - prefix - rounded;
            if (suffix != 0) {
                ::munmap(reinterpret_cast<void*>(alignedAddr + rounded), suffix);
            }
            mapped = reinterpret_cast<void*>(alignedAddr);
        }
    } else {
        mapped = ::mmap(address, rounded, prot, flags, -1, 0);
        if (mapped == MAP_FAILED && !commit) {
            mapped = ::mmap(address, rounded, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        }
    }
    if (mapped == MAP_FAILED) {
        if (traceApiEnabled()) {
            std::fprintf(stderr, "linvx: VirtualAlloc(addr=%p size=%zu type=0x%x) FAILED errno=%d\n",
                         address, size, allocationType, errno);
        }
        setErrorFromErrno();
        return nullptr;
    }
    if (traceApiEnabled() && (size >= 0x100000 || address != nullptr) && (allocationType & 0x2000u) == 0) {
        std::fprintf(stderr, "linvx: VirtualAlloc(addr=%p size=%zu type=0x%x) -> %p\n",
                     address, size, allocationType, mapped);
    }
    std::lock_guard lock(g_mu);
    g_allocations[mapped] = rounded;
    return mapped;
}

extern "C" BOOL WINAPI VirtualFree(void* address, std::size_t size, DWORD freeType) {
    if ((freeType & 0x8000u) != 0) { // MEM_RELEASE
        std::size_t length = size;
        {
            std::lock_guard lock(g_mu);
            if (auto it = g_allocations.find(address); it != g_allocations.end()) {
                length = it->second;
                g_allocations.erase(it);
            }
        }
        if (length == 0) {
            length = 4096;
        }
        if (::munmap(address, length) != 0) {
            setErrorFromErrno();
            return kFalse;
        }
        return kTrue;
    }
    if ((freeType & 0x8000u) == 0 && (address != nullptr)) { // MEM_DECOMMIT
        ::madvise(address, size == 0 ? 4096 : size, MADV_DONTNEED);
        return kTrue;
    }
    setError(kErrorInvalidParameter);
    return kFalse;
}

extern "C" BOOL WINAPI VirtualProtect(void* address, std::size_t size, DWORD newProtect,
                                      DWORD* oldProtect) {
    if (address == nullptr || oldProtect == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    *oldProtect = protToProtection(
        linuxProtectionAt(reinterpret_cast<std::uintptr_t>(address)));
    const std::uintptr_t page = reinterpret_cast<std::uintptr_t>(address) & ~std::uintptr_t{4095};
    const std::size_t length = alignUp(size + (reinterpret_cast<std::uintptr_t>(address) - page), 4096);
    if (::mprotect(reinterpret_cast<void*>(page), length, protectionToProt(newProtect)) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    return kTrue;
}

struct MemoryBasicInformation {
    void* baseAddress = nullptr;
    void* allocationBase = nullptr;
    DWORD allocationProtect = 0;
    std::size_t regionSize = 0;
    DWORD state = 0;
    DWORD protect = 0;
    DWORD type = 0;
};

extern "C" std::size_t WINAPI VirtualQuery(const void* address, MemoryBasicInformation* info,
                                           std::size_t length) {
    if (address == nullptr || info == nullptr || length < sizeof(MemoryBasicInformation)) {
        return 0;
    }
    *info = MemoryBasicInformation{};
    const auto target = reinterpret_cast<std::uintptr_t>(address);
    std::ifstream maps("/proc/self/maps");
    std::string line;
    std::uintptr_t nextStart = 0;
    while (std::getline(maps, line)) {
        unsigned long start = 0, end = 0;
        if (std::sscanf(line.c_str(), "%lx-%lx", &start, &end) != 2) {
            continue;
        }
        if (target >= start && target < end) {
            int prot = PROT_NONE;
            if (line.size() > 15) {
                if (line[10] == 'r') prot |= PROT_READ;
                if (line[11] == 'w') prot |= PROT_WRITE;
                if (line[12] == 'x') prot |= PROT_EXEC;
            }
            info->baseAddress = reinterpret_cast<void*>(start);
            info->allocationBase = reinterpret_cast<void*>(start);
            info->regionSize = end - start;
            info->state = prot == PROT_NONE ? 0x2000u : 0x1000u; // RESERVE / COMMIT
            info->protect = protToProtection(prot);
            info->type = line.find('/') != std::string::npos ? 0x1000000u : 0x20000u;
            info->allocationProtect = info->protect;
            return sizeof(MemoryBasicInformation);
        }
        if (start > target && (nextStart == 0 || start < nextStart)) {
            nextStart = start;
        }
    }
    info->baseAddress = const_cast<void*>(address);
    info->state = 0x10000u; // MEM_FREE
    info->regionSize = nextStart > target ? nextStart - target : 0x10000;
    info->protect = 0x01;
    return sizeof(MemoryBasicInformation);
}

// --- synchronization objects ----------------------------------------------------

extern "C" HANDLE WINAPI CreateEventA(void*, BOOL manualReset, BOOL initialState, const char*) {
    SyncObject* obj = makeSync(SyncObject::Kind::Event);
    obj->manualReset = manualReset != 0;
    obj->signaled = initialState != 0;
    return obj;
}

extern "C" HANDLE WINAPI CreateEventW(void*, BOOL manualReset, BOOL initialState,
                                      const std::uint16_t* name) {
    return CreateEventA(nullptr, manualReset, initialState,
                        name == nullptr ? nullptr : toUtf8Ptr(name).c_str());
}

extern "C" HANDLE WINAPI CreateWaitableTimerA(void*, BOOL manualReset, const char*) {
    SyncObject* obj = makeSync(SyncObject::Kind::Timer);
    obj->timerManualReset = manualReset != 0;
    return obj;
}

extern "C" HANDLE WINAPI CreateWaitableTimerW(void*, BOOL manualReset, const std::uint16_t*) {
    return CreateWaitableTimerA(nullptr, manualReset, nullptr);
}

extern "C" BOOL WINAPI SetWaitableTimer(HANDLE handle, const std::int64_t* dueTime,
                                        std::int32_t period, void*, void*, BOOL) {
    auto* obj = static_cast<SyncObject*>(handle);
    if (obj == nullptr || !isRegistered(g_syncHandles, handle) ||
        obj->kind != SyncObject::Kind::Timer) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    PthreadMutexLock lock(&obj->mutex);
    if (dueTime == nullptr) {
        obj->timerArmed = false;
        obj->signaled = false;
        pthread_cond_broadcast(&obj->cond);
        return kTrue;
    }
    std::uint64_t delayMs = 0;
    const std::int64_t due = *dueTime;
    if (due < 0) {
        const std::uint64_t interval =
            static_cast<std::uint64_t>(-(due + 1)) + 1ULL; // 100ns units
        delayMs = (interval + 9'999ULL) / 10'000ULL;
    }
    obj->timerPeriodMs = period > 0 ? period : 0;
    obj->timerDueMs = monotonicMs() + delayMs;
    obj->timerArmed = true;
    obj->signaled = delayMs == 0;
    pthread_cond_broadcast(&obj->cond);
    return kTrue;
}

extern "C" HANDLE WINAPI CreateMutexA(void*, BOOL initialOwner, const char*) {
    SyncObject* obj = makeSync(SyncObject::Kind::Mutex);
    obj->signaled = initialOwner == 0;
    if (initialOwner != 0) {
        obj->hasOwner = true;
        obj->owner = pthread_self();
        obj->recursion = 1;
    }
    return obj;
}

extern "C" HANDLE WINAPI CreateSemaphoreA(void*, std::int32_t initialCount, std::int32_t maximumCount,
                                          const char*) {
    if (maximumCount <= 0 || initialCount < 0 || initialCount > maximumCount) {
        setError(kErrorInvalidParameter);
        return nullptr;
    }
    SyncObject* obj = makeSync(SyncObject::Kind::Semaphore);
    obj->count = initialCount;
    obj->maxCount = maximumCount;
    obj->signaled = initialCount > 0;
    return obj;
}

extern "C" BOOL WINAPI SetEvent(HANDLE handle) {
    auto* obj = static_cast<SyncObject*>(handle);
    if (obj == nullptr || !isRegistered(g_syncHandles, handle)) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    PthreadMutexLock lock(&obj->mutex);
    obj->signaled = true;
    pthread_cond_broadcast(&obj->cond);
    return kTrue;
}

extern "C" BOOL WINAPI ResetEvent(HANDLE handle) {
    auto* obj = static_cast<SyncObject*>(handle);
    if (obj == nullptr || !isRegistered(g_syncHandles, handle)) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    PthreadMutexLock lock(&obj->mutex);
    obj->signaled = false;
    return kTrue;
}

extern "C" BOOL WINAPI ReleaseMutex(HANDLE handle) {
    auto* obj = static_cast<SyncObject*>(handle);
    if (obj == nullptr || !isRegistered(g_syncHandles, handle)) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    PthreadMutexLock lock(&obj->mutex);
    if (obj->hasOwner && pthread_equal(obj->owner, pthread_self())) {
        if (--obj->recursion <= 0) {
            obj->hasOwner = false;
            obj->recursion = 0;
            obj->signaled = true;
        }
        pthread_cond_broadcast(&obj->cond);
        return kTrue;
    }
    setError(288); // ERROR_NOT_OWNER
    return kFalse;
}

extern "C" BOOL WINAPI ReleaseSemaphore(HANDLE handle, std::int32_t releaseCount,
                                        std::int32_t* previousCount) {
    auto* obj = static_cast<SyncObject*>(handle);
    if (obj == nullptr || !isRegistered(g_syncHandles, handle) || releaseCount <= 0) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    PthreadMutexLock lock(&obj->mutex);
    if (previousCount != nullptr) {
        *previousCount = obj->count;
    }
    obj->count = std::min(obj->maxCount, obj->count + releaseCount);
    obj->signaled = obj->count > 0;
    pthread_cond_broadcast(&obj->cond);
    return kTrue;
}

extern "C" DWORD WINAPI WaitForSingleObject(HANDLE, DWORD);
extern "C" DWORD WINAPI WaitForSingleObjectEx(HANDLE handle, DWORD timeoutMs, BOOL) {
    return WaitForSingleObject(handle, timeoutMs);
}

struct InitOnceState {
    bool inProgress = false;
    bool done = false;
    void* context = nullptr;
};
std::mutex g_initOnceMu;
std::condition_variable g_initOnceCv;
std::unordered_map<void*, InitOnceState*> g_initOnceStates;

extern "C" BOOL WINAPI InitOnceBeginInitialize(void* once, DWORD flags, BOOL* pending,
                                               void** context) {
    if (once == nullptr || pending == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::unique_lock lock(g_initOnceMu);
    InitOnceState*& slot = g_initOnceStates[once];
    if (slot == nullptr) {
        slot = new InitOnceState();
    }
    InitOnceState& state = *slot;
    if ((flags & 0x1u) != 0) { // INIT_ONCE_CHECK_ONLY
        *pending = state.done ? 0 : 1;
        if (context != nullptr) {
            *context = state.done ? state.context : nullptr;
        }
        return kTrue;
    }
    while (state.inProgress) {
        g_initOnceCv.wait(lock);
    }
    if (state.done) {
        *pending = 0;
        if (context != nullptr) {
            *context = state.context;
        }
        return kTrue;
    }
    state.inProgress = true;
    *pending = 1;
    if (context != nullptr) {
        *context = nullptr;
    }
    return kTrue;
}

extern "C" BOOL WINAPI InitOnceComplete(void* once, DWORD flags, void* context) {
    if (once == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::lock_guard lock(g_initOnceMu);
    auto it = g_initOnceStates.find(once);
    if (it == g_initOnceStates.end() || it->second == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    InitOnceState& state = *it->second;
    if (!state.inProgress) {
        setError(21); // ERROR_NOT_READY
        return kFalse;
    }
    state.inProgress = false;
    if ((flags & 0x4u) == 0) { // not INIT_ONCE_INIT_FAILED
        state.done = true;
        state.context = context;
    }
    g_initOnceCv.notify_all();
    return kTrue;
}

extern "C" DWORD WINAPI WaitForSingleObject(HANDLE handle, DWORD timeoutMs) {
    if (handle == nullptr) {
        setError(kErrorInvalidParameter);
        return 0xffffffffu; // WAIT_FAILED
    }
    if (isRegistered(g_syncHandles, handle)) {
        return waitSync(static_cast<SyncObject*>(handle), timeoutMs);
    }
    if (isRegistered(g_threadHandles, handle)) {
        auto* obj = static_cast<ThreadObject*>(handle);
        const std::uint64_t deadline = timeoutMs == 0xffffffffu
                                           ? 0
                                           : GetTickCount() + timeoutMs;
        for (;;) {
            if (obj->finished) {
                return 0;
            }
            if (timeoutMs == 0) {
                return 258;
            }
            if (timeoutMs != 0xffffffffu && GetTickCount() >= deadline) {
                return 258;
            }
            Sleep(1);
        }
    }
    Sleep(timeoutMs == 0xffffffffu ? 1 : timeoutMs);
    if (timeoutMs == 0xffffffffu) {
        for (;;) {
            Sleep(10); // unknown handle waited on forever: park the caller
        }
    }
    return 258;
}

extern "C" DWORD WINAPI WaitForMultipleObjects(DWORD count, const void* handles, BOOL waitAll,
                                                DWORD timeoutMs) {
    const auto* array = static_cast<const HANDLE*>(handles);
    const std::uint64_t deadline = timeoutMs == 0xffffffffu ? 0 : GetTickCount() + timeoutMs;
    for (;;) {
        if (!waitAll) {
            for (DWORD i = 0; i < count; ++i) {
                if (isRegistered(g_syncHandles, array[i])) {
                    if (syncReady(static_cast<SyncObject*>(array[i]))) {
                        // Consume/consume-semaphore semantics via a zero-timeout wait.
                        waitSync(static_cast<SyncObject*>(array[i]), 0);
                        return i;
                    }
                } else if (isRegistered(g_threadHandles, array[i]) &&
                           static_cast<ThreadObject*>(array[i])->finished) {
                    return i;
                }
            }
        } else {
            bool allReady = count > 0;
            for (DWORD i = 0; i < count && allReady; ++i) {
                if (isRegistered(g_syncHandles, array[i])) {
                    allReady = syncReady(static_cast<SyncObject*>(array[i]));
                } else if (isRegistered(g_threadHandles, array[i])) {
                    allReady = static_cast<ThreadObject*>(array[i])->finished;
                } else {
                    allReady = false;
                }
            }
            if (allReady) {
                for (DWORD i = 0; i < count; ++i) {
                    if (isRegistered(g_syncHandles, array[i])) {
                        waitSync(static_cast<SyncObject*>(array[i]), 0);
                    }
                }
                return 0;
            }
        }
        if (timeoutMs == 0) {
            return 258;
        }
        if (timeoutMs != 0xffffffffu && GetTickCount() >= deadline) {
            return 258;
        }
        Sleep(1);
    }
}

// --- threads --------------------------------------------------------------------

extern "C" HANDLE WINAPI CreateThread(void*, std::size_t stackSize, ThreadProc proc, void* param,
                                      DWORD creationFlags, DWORD* threadId) {
#ifdef LINVX_FREEZE_DIAGNOSTICS
    if (traceApiEnabled() || threadTraceEnabled()) {
#else
    if (traceApiEnabled()) {
#endif
        const auto* words = static_cast<const std::uint32_t*>(param);
        std::uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        if (words != nullptr) {
            w0 = words[0]; w1 = words[1]; w2 = words[2]; w3 = words[3];
        }
        std::fprintf(stderr, "linvx: CreateThread(proc=%p stack=%zu flags=0x%x param=%p [%08x %08x %08x %08x])\n",
                     reinterpret_cast<void*>(proc), stackSize, creationFlags, param, w0, w1, w2, w3);
    }
    auto* object = new ThreadObject();
    object->suspended.store((creationFlags & 0x00000004u) != 0); // CREATE_SUSPENDED
    auto* start = new ThreadStart{proc, param, object};
    // Dedicated guarded stack for the title thread (leaked for the process
    // lifetime: a thread cannot safely unmap the stack it runs on).
    const TitleStack stack = allocateTitleStack(stackSize);
    start->stackTop = reinterpret_cast<std::uintptr_t>(stack.top);
    start->stackLimit = reinterpret_cast<std::uintptr_t>(stack.limit);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (stack.top != nullptr) {
        ::pthread_attr_setstack(&attr, stack.limit,
                                static_cast<std::size_t>(reinterpret_cast<std::uintptr_t>(stack.top) -
                                                         reinterpret_cast<std::uintptr_t>(stack.limit)));
    }
    if (pthread_create(&object->thread, &attr, threadTrampoline, start) != 0) {
        pthread_attr_destroy(&attr);
        delete start;
        delete object;
        setErrorFromErrno();
        return nullptr;
    }
    pthread_attr_destroy(&attr);
    {
        // Wait for the new thread to publish its Linux tid so callers get a
        // thread id comparable with GetCurrentThreadId().
        std::unique_lock lock(object->mu);
        object->cv.wait(lock, [&] { return object->tidReady; });
        if (threadId != nullptr) {
            *threadId = object->tid;
        }
#ifdef LINVX_FREEZE_DIAGNOSTICS
        if (traceApiEnabled() || threadTraceEnabled()) {
#else
        if (traceApiEnabled()) {
#endif
            std::fprintf(stderr, "linvx: CreateThread -> tid=%u stack=%p..%p\n", object->tid,
                         reinterpret_cast<void*>(stack.limit), reinterpret_cast<void*>(stack.top));
        }
    }
    g_threadHandles.insert(object);
    return object;
}

extern "C" DWORD WINAPI ResumeThread(HANDLE handle) {
    if (!isRegistered(g_threadHandles, handle)) {
        setError(kErrorInvalidHandle);
        return 0xffffffffu;
    }
    auto* obj = static_cast<ThreadObject*>(handle);
    std::lock_guard lock(obj->mu);
    const bool wasSuspended = obj->suspended.exchange(false);
    obj->cv.notify_all();
    return wasSuspended ? 1 : 0;
}
extern "C" DWORD WINAPI SuspendThread(HANDLE handle) {
    if (!isRegistered(g_threadHandles, handle)) {
        setError(kErrorInvalidHandle);
        return 0xffffffffu;
    }
    static_cast<ThreadObject*>(handle)->suspended.store(true);
    return 0;
}

extern "C" BOOL WINAPI GetExitCodeThread(HANDLE handle, DWORD* exitCode) {
    if (!isRegistered(g_threadHandles, handle) || exitCode == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    auto* obj = static_cast<ThreadObject*>(handle);
    *exitCode = obj->finished ? obj->exitCode : 259;
    return kTrue;
}

extern "C" BOOL WINAPI TerminateThread(HANDLE handle, DWORD exitCode) {
    if (!isRegistered(g_threadHandles, handle)) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    auto* obj = static_cast<ThreadObject*>(handle);
    pthread_cancel(obj->thread);
    obj->exitCode = exitCode;
    obj->finished = true;
    return kTrue;
}

extern "C" HANDLE WINAPI OpenThread(DWORD, BOOL, DWORD) {
    auto* object = new ThreadObject();
    object->thread = pthread_self();
    object->finished = true;
    object->exitCode = 0;
    g_threadHandles.insert(object);
    return object;
}

extern "C" DWORD WINAPI GetThreadPriority(HANDLE) { return 0; } // THREAD_PRIORITY_NORMAL
extern "C" BOOL WINAPI SetThreadPriority(HANDLE, int) { return kTrue; }
extern "C" BOOL WINAPI SetThreadPriorityBoost(HANDLE, BOOL) { return kTrue; }
extern "C" DWORD WINAPI SetThreadAffinityMask(HANDLE, std::uintptr_t) {
    return static_cast<std::uintptr_t>(-1);
}

extern HandleSet g_mappingHandles;
extern HandleSet g_findHandles;

extern "C" BOOL WINAPI CloseHandle(HANDLE handle) {
    if (handle == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const auto asInt = reinterpret_cast<std::uintptr_t>(handle);
    if (asInt == static_cast<std::uintptr_t>(-1) || asInt == static_cast<std::uintptr_t>(-2)) {
        return kTrue; // pseudo-handles (process/thread)
    }
    if (handle == &g_stdIn || handle == &g_stdOut || handle == &g_stdErr) {
        return kTrue;
    }
    if (g_fileHandles.erase(handle) > 0) {
        auto* obj = static_cast<FileObject*>(handle);
        if (obj->fd >= 0) {
            ::close(obj->fd);
        }
        delete obj;
        return kTrue;
    }
    if (g_syncHandles.erase(handle) > 0) {
        destroySync(static_cast<SyncObject*>(handle));
        return kTrue;
    }
    if (g_mappingHandles.erase(handle) > 0) {
        return kTrue; // mapping object intentionally leaked in this milestone
    }
    if (g_findHandles.erase(handle) > 0) {
        return kTrue; // find state intentionally leaked in this milestone
    }
    if (g_threadHandles.erase(handle) > 0) {
        delete static_cast<ThreadObject*>(handle);
        return kTrue;
    }
    {
        std::lock_guard lock(g_handleMu);
        if (g_snapshotIndex.erase(handle) > 0) {
            delete static_cast<unsigned char*>(handle);
            return kTrue;
        }
    }
    setError(kErrorInvalidHandle);
    return kFalse;
}

// Process and module enumeration reports the expected process tree rooted at
// the current executable (GTAIV.exe <- LaunchGTAIV.exe <- RGSC.exe).
constexpr DWORD kFakeLaunchPid = 0x1001;
constexpr DWORD kFakeRgscPid = 0x1002;
constexpr std::uintptr_t kFakeLaunchProcessHandle = 0x51000001u;
constexpr std::uintptr_t kFakeRgscProcessHandle = 0x51000002u;
constexpr std::uintptr_t kFakeLaunchModuleHandle = 0x52000001u;
constexpr std::uintptr_t kFakeRgscModuleHandle = 0x52000002u;

extern "C" HANDLE WINAPI OpenProcess(DWORD, BOOL, DWORD processId) {
    if (processId == static_cast<DWORD>(::getpid())) {
        return GetCurrentProcess();
    }
    if (processId == kFakeLaunchPid) {
        return reinterpret_cast<HANDLE>(kFakeLaunchProcessHandle);
    }
    if (processId == kFakeRgscPid) {
        return reinterpret_cast<HANDLE>(kFakeRgscProcessHandle);
    }
    setError(5); // ERROR_ACCESS_DENIED
    return nullptr;
}

extern "C" DWORD WINAPI GetProcessId(HANDLE) { return static_cast<DWORD>(::getpid()); }

extern "C" BOOL WINAPI DuplicateHandle(HANDLE, HANDLE source, HANDLE, HANDLE* target, DWORD, BOOL,
                                       DWORD) {
    if (target == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    *target = source;
    return kTrue;
}

extern "C" BOOL WINAPI GetProcessAffinityMask(HANDLE, std::uintptr_t* processMask,
                                              std::uintptr_t* systemMask) {
    const long cores = ::sysconf(_SC_NPROCESSORS_ONLN);
    const std::uintptr_t mask = cores >= 32 ? 0xffffffffu : ((1u << cores) - 1u);
    if (processMask != nullptr) {
        *processMask = mask;
    }
    if (systemMask != nullptr) {
        *systemMask = mask;
    }
    return kTrue;
}

bool fillProcessEntry(void* raw, std::size_t index) {
    if (raw == nullptr) {
        return false;
    }
    struct Entry {
        DWORD pid = 0;
        DWORD parent = 0;
        const char* name = "";
    };
    static constexpr Entry kEntries[3] = {
        {0, kFakeLaunchPid, "GTAIV.exe"},
        {kFakeLaunchPid, kFakeRgscPid, "LaunchGTAIV.exe"},
        {kFakeRgscPid, 0, "RGSC.exe"},
    };
    if (index >= 3) {
        return false;
    }
    auto* bytes = static_cast<unsigned char*>(raw);
    const DWORD size = *reinterpret_cast<DWORD*>(bytes);
    if (size < 0x128) {
        return false;
    }
    std::memset(bytes + 4, 0, size - 4);
    *reinterpret_cast<DWORD*>(bytes + 0) = size;
    const Entry& e = kEntries[index == 0 ? 0 : index];
    // Entry 0 uses the real current process id.
    *reinterpret_cast<DWORD*>(bytes + 8) = index == 0 ? static_cast<DWORD>(::getpid()) : e.pid;
    *reinterpret_cast<DWORD*>(bytes + 24) = e.parent;
    std::strncpy(reinterpret_cast<char*>(bytes + 36), e.name, 259);
    return true;
}

extern "C" HANDLE WINAPI CreateToolhelp32Snapshot(DWORD flags, DWORD) {
    if ((flags & 0x00000002u) != 0) { // TH32CS_SNAPPROCESS
        auto* token = new unsigned char(0);
        std::lock_guard lock(g_handleMu);
        g_snapshotIndex[token] = 0;
        return token;
    }
    setError(kErrorInvalidParameter);
    return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(-1));
}
extern "C" BOOL WINAPI Process32First(HANDLE snapshot, void* entry) {
    {
        std::lock_guard lock(g_handleMu);
        auto it = g_snapshotIndex.find(snapshot);
        if (it == g_snapshotIndex.end()) {
            setError(kErrorInvalidHandle);
            return kFalse;
        }
        it->second = 0;
    }
    return fillProcessEntry(entry, 0) ? kTrue : kFalse;
}
extern "C" BOOL WINAPI Process32Next(HANDLE snapshot, void* entry) {
    std::size_t index = 0;
    {
        std::lock_guard lock(g_handleMu);
        auto it = g_snapshotIndex.find(snapshot);
        if (it == g_snapshotIndex.end()) {
            setError(kErrorInvalidHandle);
            return kFalse;
        }
        index = ++it->second;
    }
    if (!fillProcessEntry(entry, index)) {
        setError(18); // ERROR_NO_MORE_FILES
        return kFalse;
    }
    return kTrue;
}

// --- files ------------------------------------------------------------------------

FileObject* makeFile(int fd) {
    auto* obj = new FileObject{fd};
    g_fileHandles.insert(obj);
    return obj;
}

int fdOf(HANDLE handle) {
    if (handle == &g_stdIn || handle == &g_stdOut || handle == &g_stdErr) {
        return static_cast<FileObject*>(handle)->fd;
    }
    if (isRegistered(g_fileHandles, handle)) {
        return static_cast<FileObject*>(handle)->fd;
    }
    return -1;
}

HANDLE invalidHandle() { return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(-1)); }

std::string linuxPathOfFd(int fd) {
    if (fd < 0) {
        return {};
    }
    const std::string link = "/proc/self/fd/" + std::to_string(fd);
    char buffer[4096]{};
    const ssize_t length = ::readlink(link.c_str(), buffer, sizeof(buffer) - 1);
    if (length <= 0) {
        return {};
    }
    return std::string(buffer, static_cast<std::size_t>(length));
}

extern "C" HANDLE WINAPI CreateFileA(const char* name, DWORD desiredAccess, DWORD, void*,
                                     DWORD creationDisposition, DWORD, HANDLE) {
    if (name == nullptr) {
        setError(kErrorInvalidParameter);
        return invalidHandle();
    }
    const bool wantRead = (desiredAccess & 0x8000'0000u) != 0;
    const bool wantWrite = (desiredAccess & 0x4000'0000u) != 0;
    int flags = wantRead && wantWrite ? O_RDWR : wantWrite ? O_WRONLY : O_RDONLY;
    switch (creationDisposition) {
    case 1: flags |= O_CREAT | O_EXCL; break;  // CREATE_NEW
    case 2: flags |= O_CREAT | O_TRUNC; break; // CREATE_ALWAYS
    case 4: flags |= O_CREAT; break;           // OPEN_ALWAYS
    case 5: flags |= O_TRUNC; break;           // TRUNCATE_EXISTING
    default: break;                            // OPEN_EXISTING
    }
    const bool wantsWrite =
        (desiredAccess & (0x40000000u | 0x10000000u | 0x02000000u | 0x00000002u |
                          0x00000004u | 0x00000010u | 0x00000100u | 0x00040000u |
                          0x00080000u)) != 0;
    std::string path = winPathToLinux(name);
    if (!wantsWrite && (creationDisposition == 3 || creationDisposition == 4)) {
        path = resolveOverlayPath(path);
    }
    const int fd = ::open(path.c_str(), flags, 0666);
    if (traceApiEnabled()) {
        std::fprintf(stderr, "linvx: CreateFileA(%s -> %s, acc=0x%x disp=%u) fd=%d\n",
                     name, path.c_str(), desiredAccess, creationDisposition, fd);
    }
    if (fd < 0) {
        setErrorFromErrno();
        return invalidHandle();
    }
    return makeFile(fd);
}

extern "C" HANDLE WINAPI CreateFileW(const std::uint16_t* name, DWORD desiredAccess, DWORD share,
                                     void* security, DWORD disposition, DWORD flags, HANDLE templ) {
    const std::string utf8 = toUtf8Ptr(name);
    return CreateFileA(utf8.c_str(), desiredAccess, share, security, disposition, flags, templ);
}

// 32-bit OVERLAPPED (layout matches Win32: Internal, InternalHigh, Offset,
// OffsetHigh, hEvent).
struct Overlapped32 {
    DWORD internal = 0;
    DWORD internalHigh = 0;
    DWORD offset = 0;
    DWORD offsetHigh = 0;
    void* event = nullptr;
};
static_assert(sizeof(Overlapped32) == 20);

extern "C" BOOL WINAPI SetEvent(HANDLE);

std::int64_t overlappedOffset(const void* overlapped) {
    if (overlapped == nullptr) {
        return -1;
    }
    const auto* ov = static_cast<const Overlapped32*>(overlapped);
    return static_cast<std::int64_t>((static_cast<std::uint64_t>(ov->offsetHigh) << 32) |
                                     ov->offset);
}

extern "C" BOOL WINAPI ReadFile(HANDLE handle, void* buffer, DWORD bytesToRead, DWORD* bytesRead,
                                void* overlapped) {
    const int fd = fdOf(handle);
    if (fd < 0 || buffer == nullptr) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    const std::int64_t offset = overlappedOffset(overlapped);
    ssize_t done = 0;
    do {
        done = offset >= 0 ? ::pread(fd, buffer, bytesToRead, static_cast<off_t>(offset))
                           : ::read(fd, buffer, bytesToRead);
    } while (done < 0 && errno == EINTR);
    if (traceApiEnabled()) {
        std::fprintf(stderr, "linvx: ReadFile(fd=%d, req=%u, off=%lld) -> %zd first=%08x\n", fd,
                     bytesToRead, static_cast<long long>(offset), done,
                     done >= 4 ? *static_cast<unsigned int*>(buffer) : 0u);
    }
    if (done < 0) {
        setErrorFromErrno();
        return kFalse;
    }
    if (bytesRead != nullptr) {
        *bytesRead = static_cast<DWORD>(done);
    }
    if (overlapped != nullptr) {
        auto* ov = static_cast<Overlapped32*>(overlapped);
        ov->internal = 0; // STATUS_SUCCESS
        ov->internalHigh = static_cast<DWORD>(done);
        if (ov->event != nullptr) {
            (void)SetEvent(ov->event);
        }
    }
    return kTrue;
}

extern "C" BOOL WINAPI WriteFile(HANDLE handle, const void* buffer, DWORD bytesToWrite,
                                 DWORD* bytesWritten, void* overlapped) {
    const int fd = fdOf(handle);
    if (fd < 0 || buffer == nullptr) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    const std::int64_t offset = overlappedOffset(overlapped);
    ssize_t done = 0;
    do {
        done = offset >= 0 ? ::pwrite(fd, buffer, bytesToWrite, static_cast<off_t>(offset))
                           : ::write(fd, buffer, bytesToWrite);
    } while (done < 0 && errno == EINTR);
    if (done < 0) {
        setErrorFromErrno();
        return kFalse;
    }
    if (bytesWritten != nullptr) {
        *bytesWritten = static_cast<DWORD>(done);
    }
    if (overlapped != nullptr) {
        auto* ov = static_cast<Overlapped32*>(overlapped);
        ov->internal = 0;
        ov->internalHigh = static_cast<DWORD>(done);
        if (ov->event != nullptr) {
            (void)SetEvent(ov->event);
        }
    }
    return kTrue;
}

extern "C" DWORD WINAPI GetFileSize(HANDLE handle, DWORD* high) {
    const int fd = fdOf(handle);
    if (fd < 0) {
        setError(kErrorInvalidHandle);
        return 0xffffffffu;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        setErrorFromErrno();
        return 0xffffffffu;
    }
    if (high != nullptr) {
        *high = static_cast<DWORD>(st.st_size >> 32);
    }
    return static_cast<DWORD>(st.st_size);
}

extern "C" BOOL WINAPI GetFileSizeEx(HANDLE handle, std::int64_t* size) {
    const int fd = fdOf(handle);
    if (fd < 0 || size == nullptr) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    *size = static_cast<std::int64_t>(st.st_size);
    return kTrue;
}

extern "C" DWORD WINAPI GetFinalPathNameByHandleW(HANDLE handle, std::uint16_t* path, DWORD chars,
                                                   DWORD) {
    const int fd = fdOf(handle);
    const std::string linux = linuxPathOfFd(fd);
    if (fd < 0 || linux.empty()) {
        setError(kErrorInvalidHandle);
        return 0;
    }
    const std::u16string wide = utf8ToWide(toWinSlashes(linux));
    const DWORD needed = static_cast<DWORD>(wide.size() + 1);
    if (path == nullptr || chars == 0) {
        return needed;
    }
    const std::size_t copied = std::min<std::size_t>(wide.size(), static_cast<std::size_t>(chars - 1));
    std::memcpy(path, wide.data(), copied * sizeof(char16_t));
    path[copied] = 0;
    return chars >= needed ? static_cast<DWORD>(wide.size()) : needed;
}

extern "C" BOOL WINAPI GetFileInformationByHandleEx(HANDLE handle, int infoClass, void* info,
                                                     DWORD size) {
    const int fd = fdOf(handle);
    if (fd < 0 || info == nullptr) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    std::memset(info, 0, size);
    const auto put32 = [&](std::size_t off, std::uint32_t value) {
        if (off + sizeof(value) <= size) {
            std::memcpy(static_cast<std::uint8_t*>(info) + off, &value, sizeof(value));
        }
    };
    const auto put64 = [&](std::size_t off, std::uint64_t value) {
        if (off + sizeof(value) <= size) {
            std::memcpy(static_cast<std::uint8_t*>(info) + off, &value, sizeof(value));
        }
    };
    const auto put8 = [&](std::size_t off, std::uint8_t value) {
        if (off < size) {
            static_cast<std::uint8_t*>(info)[off] = value;
        }
    };
    switch (infoClass) {
    case 0: // FileBasicInfo
        if (size < 36) {
            setError(122); // ERROR_INSUFFICIENT_BUFFER
            return kFalse;
        }
        put64(0, fileTimeFromUnix(st.st_ctime));
        put64(8, fileTimeFromUnix(st.st_atime));
        put64(16, fileTimeFromUnix(st.st_mtime));
        put64(24, fileTimeFromUnix(st.st_ctime));
        put32(32, S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
        return kTrue;
    case 1: // FileStandardInfo
        if (size < 24) {
            setError(122);
            return kFalse;
        }
        put64(0, S_ISDIR(st.st_mode) ? 0 : static_cast<std::uint64_t>(st.st_size));
        put64(8, S_ISDIR(st.st_mode) ? 0 : static_cast<std::uint64_t>(st.st_size));
        put32(16, 1);
        put8(20, 0);
        put8(21, S_ISDIR(st.st_mode) ? 1 : 0);
        return kTrue;
    case 2: { // FileNameInfo
        if (size < 4) {
            setError(122);
            return kFalse;
        }
        const std::string linux = linuxPathOfFd(fd);
        if (linux.empty()) {
            setError(kErrorInvalidHandle);
            return kFalse;
        }
        const std::u16string wide = utf8ToWide(toWinSlashes(linux));
        const std::size_t bytes = wide.size() * sizeof(char16_t);
        if (size < 4 + bytes) {
            setError(122);
            return kFalse;
        }
        put32(0, static_cast<std::uint32_t>(bytes));
        std::memcpy(static_cast<std::uint8_t*>(info) + 4, wide.data(), bytes);
        return kTrue;
    }
    case 9: // FileAttributeTagInfo
        if (size < 8) {
            setError(122);
            return kFalse;
        }
        put32(0, S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
        put32(4, 0);
        return kTrue;
    case 18: // FileIdInfo
        if (size < 24) {
            setError(122);
            return kFalse;
        }
        put64(0, static_cast<std::uint64_t>(st.st_dev));
        put64(8, static_cast<std::uint64_t>(st.st_ino));
        put64(16, static_cast<std::uint64_t>(st.st_ino >> 32));
        return kTrue;
    default:
        setError(kErrorInvalidParameter);
        return kFalse;
    }
}

extern "C" DWORD WINAPI SetFilePointer(HANDLE handle, std::int32_t distance, std::int32_t* high,
                                       DWORD method) {
    const int fd = fdOf(handle);
    if (fd < 0) {
        setError(kErrorInvalidHandle);
        return 0xffffffffu;
    }
    std::int64_t offset = distance;
    if (high != nullptr) {
        offset |= static_cast<std::int64_t>(*high) << 32;
    }
    const int whence = method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END;
    const off_t pos = ::lseek(fd, static_cast<off_t>(offset), whence);
    if (pos == static_cast<off_t>(-1)) {
        setErrorFromErrno();
        return 0xffffffffu;
    }
    if (high != nullptr) {
        *high = static_cast<std::int32_t>(pos >> 32);
    }
    if (traceApiEnabled()) {
        std::fprintf(stderr, "linvx: SetFilePointer(fd=%d, off=%lld, method=%u) -> %lld\n", fd,
                     static_cast<long long>(offset), method, static_cast<long long>(pos));
    }
    return static_cast<DWORD>(pos);
}

extern "C" BOOL WINAPI SetFilePointerEx(HANDLE handle, std::int64_t distance,
                                        std::int64_t* newPosition, DWORD method) {
    const int fd = fdOf(handle);
    if (fd < 0) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    const int whence = method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END;
    const off_t pos = ::lseek(fd, static_cast<off_t>(distance), whence);
    if (pos == static_cast<off_t>(-1)) {
        setErrorFromErrno();
        return kFalse;
    }
    if (newPosition != nullptr) {
        *newPosition = static_cast<std::int64_t>(pos);
    }
    return kTrue;
}

extern "C" BOOL WINAPI SetEndOfFile(HANDLE handle) {
    const int fd = fdOf(handle);
    if (fd < 0) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    const off_t pos = ::lseek(fd, 0, SEEK_CUR);
    if (pos == static_cast<off_t>(-1) || ::ftruncate(fd, pos) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    return kTrue;
}

extern "C" BOOL WINAPI FlushFileBuffers(HANDLE handle) {
    const int fd = fdOf(handle);
    if (fd < 0) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    return ::fsync(fd) == 0 ? kTrue : kFalse;
}

extern "C" BOOL WINAPI AreFileApisANSI() { return kTrue; }
extern "C" void WINAPI SetFileApisToANSI() {}
extern "C" void WINAPI SetFileApisToOEM() {}

extern "C" DWORD WINAPI GetFileType(HANDLE handle) {
    const int fd = fdOf(handle);
    if (fd < 0) {
        return 0;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        return 0;
    }
    if (S_ISDIR(st.st_mode)) return 0x0004; // FILE_TYPE_DISK (dir shares the code here)
    if (S_ISCHR(st.st_mode)) return 0x0002; // FILE_TYPE_CHAR
    if (S_ISFIFO(st.st_mode)) return 0x0003; // FILE_TYPE_PIPE
    return 0x0001; // FILE_TYPE_DISK
}

extern "C" BOOL WINAPI DeleteFileA(const char* name) {
    if (name == nullptr || ::unlink(winPathToLinux(name).c_str()) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    return kTrue;
}

extern "C" BOOL WINAPI DeleteFileW(const std::uint16_t* name) {
    return DeleteFileA(toUtf8Ptr(name).c_str());
}

extern "C" BOOL WINAPI MoveFileA(const char* from, const char* to) {
    if (from == nullptr || to == nullptr ||
        ::rename(winPathToLinux(from).c_str(), winPathToLinux(to).c_str()) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    return kTrue;
}

extern "C" BOOL WINAPI CopyFileA(const char* from, const char* to, BOOL failIfExists) {
    if (from == nullptr || to == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const std::string src = winPathToLinux(from);
    const std::string dst = winPathToLinux(to);
    struct stat st {};
    if (::stat(dst.c_str(), &st) == 0 && failIfExists) {
        setError(80); // ERROR_FILE_EXISTS
        return kFalse;
    }
    std::ifstream in(src, std::ios::binary);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!in || !out) {
        setErrorFromErrno();
        return kFalse;
    }
    out << in.rdbuf();
    return out.good() ? kTrue : kFalse;
}

extern "C" BOOL WINAPI CreateDirectoryA(const char* name, void*) {
    if (name == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    if (::mkdir(winPathToLinux(name).c_str(), 0777) != 0) {
        if (errno == EEXIST) {
            setError(183); // ERROR_ALREADY_EXISTS
        } else if (errno == ENOENT) {
            setError(3); // ERROR_PATH_NOT_FOUND
        } else {
            setErrorFromErrno();
        }
        return kFalse;
    }
    return kTrue;
}

extern "C" BOOL WINAPI CreateDirectoryW(const std::uint16_t* name, void*) {
    return CreateDirectoryA(toUtf8Ptr(name).c_str(), nullptr);
}

extern "C" BOOL WINAPI RemoveDirectoryA(const char* name) {
    if (name == nullptr || ::rmdir(winPathToLinux(name).c_str()) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    return kTrue;
}

extern "C" DWORD WINAPI GetFileAttributesA(const char* name) {
    if (name == nullptr) {
        return 0xffffffffu;
    }
    const std::string path = resolveOverlayPath(winPathToLinux(name));
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return 0xffffffffu;
    }
    DWORD attrs = 0x80; // NORMAL
    if (S_ISDIR(st.st_mode)) attrs |= 0x10;
    if ((st.st_mode & S_IWUSR) == 0) attrs |= 0x01;
    return attrs;
}

extern "C" DWORD WINAPI GetFileAttributesW(const std::uint16_t* name) {
    return GetFileAttributesA(toUtf8Ptr(name).c_str());
}

extern "C" BOOL WINAPI SetFileAttributesA(const char* name, DWORD attrs) {
    struct stat st {};
    if (name == nullptr || ::stat(winPathToLinux(name).c_str(), &st) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    const mode_t mode = (attrs & 0x01) ? (st.st_mode & ~0222) : (st.st_mode | 0222);
    return ::chmod(winPathToLinux(name).c_str(), mode) == 0 ? kTrue : kFalse;
}

extern "C" BOOL WINAPI GetDiskFreeSpaceExA(const char* dir, std::uint64_t* freeAvailable,
                                           std::uint64_t* totalBytes, std::uint64_t* freeBytes) {
    struct statvfs vfs {};
    const std::string path = dir == nullptr ? std::string(".") : winPathToLinux(dir);
    if (::statvfs(path.c_str(), &vfs) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    if (freeAvailable != nullptr) *freeAvailable = vfs.f_bavail * vfs.f_frsize;
    if (totalBytes != nullptr) *totalBytes = vfs.f_blocks * vfs.f_frsize;
    if (freeBytes != nullptr) *freeBytes = vfs.f_bfree * vfs.f_frsize;
    return kTrue;
}

extern "C" DWORD WINAPI GetDriveTypeA(const char* root) {
    (void)root;
    return 3; // DRIVE_FIXED
}

extern "C" BOOL WINAPI GetDiskFreeSpaceW(const std::uint16_t* root, DWORD* sectorsPerCluster,
                                         DWORD* bytesPerSector, DWORD* freeClusters,
                                         DWORD* totalClusters) {
    (void)root;
    if (sectorsPerCluster != nullptr) *sectorsPerCluster = 8;
    if (bytesPerSector != nullptr) *bytesPerSector = 512;
    struct statvfs vfs {};
    const char* path = "/";
    if (::statvfs(path, &vfs) == 0) {
        const std::uint64_t clusterBytes = 8ull * 512ull;
        if (freeClusters != nullptr) *freeClusters = static_cast<DWORD>(vfs.f_bavail * vfs.f_frsize / clusterBytes);
        if (totalClusters != nullptr) *totalClusters = static_cast<DWORD>(vfs.f_blocks * vfs.f_frsize / clusterBytes);
    } else {
        if (freeClusters != nullptr) *freeClusters = 0x10000;
        if (totalClusters != nullptr) *totalClusters = 0x40000;
    }
    return kTrue;
}

extern "C" BOOL WINAPI GetVolumeInformationA(const char* root, char* volumeName,
                                             DWORD volumeNameSize, DWORD* serial,
                                             DWORD* maxComponentLength, DWORD* filesystemFlags,
                                             char* filesystemName, DWORD filesystemNameSize) {
    if (root == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    if (volumeName != nullptr && volumeNameSize > 0) {
        volumeName[0] = '\0';
    }
    if (serial != nullptr) *serial = 0x1A2B3C4Du;
    if (maxComponentLength != nullptr) *maxComponentLength = 255;
    if (filesystemFlags != nullptr) *filesystemFlags = 0x000200ffu; // NTFS-style flags
    if (filesystemName != nullptr && filesystemNameSize > 0) {
        copyToBuffer(filesystemName, filesystemNameSize, "NTFS");
    }
    return kTrue;
}

extern "C" BOOL WINAPI GetVolumeInformationW(const std::uint16_t* root, std::uint16_t* volumeName,
                                             DWORD volumeNameChars, DWORD* serial,
                                             DWORD* maxComponentLength, DWORD* filesystemFlags,
                                             std::uint16_t* filesystemName,
                                             DWORD filesystemNameChars) {
    if (root == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    if (volumeName != nullptr && volumeNameChars > 0) {
        volumeName[0] = 0;
    }
    if (serial != nullptr) *serial = 0x1A2B3C4Du;
    if (maxComponentLength != nullptr) *maxComponentLength = 255;
    if (filesystemFlags != nullptr) *filesystemFlags = 0x000200ffu;
    if (filesystemName != nullptr && filesystemNameChars > 0) {
        copyToWideBuffer(filesystemName, filesystemNameChars, u"NTFS");
    }
    return kTrue;
}

extern "C" DWORD WINAPI GetVersion() {
    // Windows 7 / NT 6.1 build 7601, matching GetVersionExA and the PEB.
    return 0x1DB10106u;
}

extern "C" DWORD WINAPI GetFullPathNameA(const char* name, DWORD bufferSize, char* buffer,
                                          char** filePart) {
    if (name == nullptr) {
        setError(kErrorInvalidParameter);
        return 0;
    }
    std::filesystem::path p = winPathToLinux(name);
    std::error_code ec;
    p = std::filesystem::weakly_canonical(p, ec);
    const std::string text = toWinSlashes(p.string());
    if (filePart != nullptr) {
        *filePart = buffer + (text.size() - p.filename().string().size());
    }
    return copyToBuffer(buffer, bufferSize, text);
}

extern "C" DWORD WINAPI GetFullPathNameW(const std::uint16_t* name, DWORD bufferChars,
                                         std::uint16_t* buffer, std::uint16_t** filePart) {
    const std::string utf8 = toUtf8Ptr(name);
    std::filesystem::path p = winPathToLinux(utf8);
    std::error_code ec;
    p = std::filesystem::weakly_canonical(p, ec);
    const std::u16string wide = utf8ToWide(toWinSlashes(p.string()));
    if (filePart != nullptr && buffer != nullptr) {
        *filePart = buffer + (wide.size() - p.filename().u16string().size());
    }
    return copyToWideBuffer(buffer, bufferChars, wide);
}

extern "C" DWORD WINAPI GetTempPathA(DWORD bufferSize, char* buffer) {
    const char* tmp = std::getenv("TMPDIR");
    std::string path = tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp";
    path = toWinSlashes(path);
    if (path.empty() || path.back() != '\\') path.push_back('\\');
    if (buffer == nullptr || bufferSize == 0) return static_cast<DWORD>(path.size() + 1);
    const std::size_t copied = std::min<std::size_t>(path.size(), bufferSize - 1);
    std::memcpy(buffer, path.data(), copied);
    buffer[copied] = '\0';
    return static_cast<DWORD>(copied);
}
extern "C" DWORD WINAPI GetCurrentDirectoryA(DWORD bufferSize, char* buffer) {
    std::error_code ec;
    const std::string text = toWinSlashes(std::filesystem::current_path(ec).string());
    return copyToBuffer(buffer, bufferSize, text);
}
extern "C" DWORD WINAPI GetCurrentDirectoryW(DWORD bufferSize, std::uint16_t* buffer) {
    std::error_code ec;
    const std::string text = toWinSlashes(std::filesystem::current_path(ec).string());
    return copyToWideBuffer(buffer, bufferSize, utf8ToWide(text));
}
extern "C" BOOL WINAPI SetCurrentDirectoryA(const char* path) {
    if (path == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::error_code ec;
    std::filesystem::current_path(winPathToLinux(path), ec);
    if (ec) {
        setError(2);
        return kFalse;
    }
    return kTrue;
}
extern "C" BOOL WINAPI SetCurrentDirectoryW(const std::uint16_t* path) {
    const std::string utf8 = path == nullptr ? std::string{} : toUtf8Ptr(path);
    return SetCurrentDirectoryA(path == nullptr ? nullptr : utf8.c_str());
}

struct FindState {
    std::vector<std::filesystem::path> entries;
    std::size_t index = 0;
};
HandleSet g_findHandles;

struct Win32FindDataA {
    DWORD attributes = 0;
    std::uint64_t creation = 0, lastAccess = 0, lastWrite = 0;
    DWORD sizeHigh = 0, sizeLow = 0, reserved0 = 0, reserved1 = 0;
    char fileName[260]{};
    char alternateFileName[14]{};
};
struct Win32FindDataW {
    DWORD attributes = 0;
    std::uint64_t creation = 0, lastAccess = 0, lastWrite = 0;
    DWORD sizeHigh = 0, sizeLow = 0, reserved0 = 0, reserved1 = 0;
    char16_t fileName[260]{};
    char16_t alternateFileName[14]{};
};

void fillFindA(const std::filesystem::path& path, Win32FindDataA& out) {
    out = Win32FindDataA{};
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0) {
        out.attributes = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
        out.creation = fileTimeFromUnix(st.st_ctime);
        out.lastAccess = fileTimeFromUnix(st.st_atime);
        out.lastWrite = fileTimeFromUnix(st.st_mtime);
        out.sizeHigh = static_cast<DWORD>(st.st_size >> 32);
        out.sizeLow = static_cast<DWORD>(st.st_size);
    }
    const std::string name = path.filename().string();
    std::strncpy(out.fileName, name.c_str(), sizeof(out.fileName) - 1);
}

void fillFindW(const std::filesystem::path& path, Win32FindDataW& out) {
    out = Win32FindDataW{};
    Win32FindDataA narrow{};
    fillFindA(path, narrow);
    out.attributes = narrow.attributes;
    out.creation = narrow.creation;
    out.lastAccess = narrow.lastAccess;
    out.lastWrite = narrow.lastWrite;
    out.sizeHigh = narrow.sizeHigh;
    out.sizeLow = narrow.sizeLow;
    const std::u16string name = utf8ToWide(path.filename().string());
    std::memcpy(out.fileName, name.data(), std::min<std::size_t>(name.size(), 259) * sizeof(char16_t));
}

HANDLE findFirst(const std::string& pattern, bool wide, void* data) {
    const std::string linux = winPathToLinux(pattern);
    const std::size_t slash = linux.find_last_of('/');
    std::string dir = slash == std::string::npos ? std::string(".") : linux.substr(0, slash);
    if (dir.empty()) dir = "/";
    const std::string wild = slash == std::string::npos ? linux : linux.substr(slash + 1);

    std::vector<std::filesystem::path> entries;
    std::error_code ec;
    if (wild.find_first_of("*?") == std::string::npos) {
        std::filesystem::path exact = std::filesystem::path(dir) / wild;
        const std::string overlaid = overlayCandidateFor(exact.string());
        if (!overlaid.empty()) {
            exact = overlaid;
        }
        if (std::filesystem::exists(exact, ec)) {
            entries.push_back(exact);
        }
    } else {
        const std::string overlayDir = overlayCandidateFor(dir);
        std::map<std::string, std::filesystem::path> matched;
        const auto collect = [&](const std::string& directory, bool overrideEntries) {
            std::error_code dirEc;
            for (const auto& entry : std::filesystem::directory_iterator(directory, dirEc)) {
                const std::string name = entry.path().filename().string();
                if (!(wild == "*.*" || ::fnmatch(wild.c_str(), name.c_str(), 0) == 0)) {
                    continue;
                }
                std::string key = name;
                std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
                    return static_cast<char>(std::tolower(c));
                });
                if (overrideEntries || !matched.contains(key)) {
                    matched[key] = entry.path();
                }
            }
        };
        collect(dir, false);
        if (!overlayDir.empty()) {
            collect(overlayDir, true);
        }
        for (auto& [key, path] : matched) {
            (void)key;
            entries.push_back(std::move(path));
        }
    }
    if (entries.empty()) {
        setError(2); // ERROR_FILE_NOT_FOUND
        return invalidHandle();
    }
    auto* state = new FindState{std::move(entries), 0};
    if (wide) {
        fillFindW(state->entries[0], *static_cast<Win32FindDataW*>(data));
    } else {
        fillFindA(state->entries[0], *static_cast<Win32FindDataA*>(data));
    }
    g_findHandles.insert(state);
    return state;
}

BOOL findNext(HANDLE handle, void* data, bool wide) {
    if (!g_findHandles.contains(handle)) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    auto* state = static_cast<FindState*>(handle);
    if (++state->index >= state->entries.size()) {
        setError(18); // ERROR_NO_MORE_FILES
        return kFalse;
    }
    if (wide) {
        fillFindW(state->entries[state->index], *static_cast<Win32FindDataW*>(data));
    } else {
        fillFindA(state->entries[state->index], *static_cast<Win32FindDataA*>(data));
    }
    return kTrue;
}

extern "C" HANDLE WINAPI FindFirstFileA(const char* pattern, Win32FindDataA* data) {
    if (pattern == nullptr || data == nullptr) {
        setError(kErrorInvalidParameter);
        return invalidHandle();
    }
    return findFirst(pattern, false, data);
}
extern "C" HANDLE WINAPI FindFirstFileW(const std::uint16_t* pattern, Win32FindDataW* data) {
    if (pattern == nullptr || data == nullptr) {
        setError(kErrorInvalidParameter);
        return invalidHandle();
    }
    return findFirst(toUtf8Ptr(pattern), true, data);
}
extern "C" HANDLE WINAPI FindFirstFileExW(const std::uint16_t* pattern, int, void* data, int,
                                          void*, DWORD) {
    if (pattern == nullptr || data == nullptr) {
        setError(kErrorInvalidParameter);
        return invalidHandle();
    }
    return FindFirstFileW(pattern, static_cast<Win32FindDataW*>(data));
}
extern "C" BOOL WINAPI FindNextFileA(HANDLE handle, Win32FindDataA* data) {
    return data != nullptr && findNext(handle, data, false) ? kTrue : kFalse;
}
extern "C" BOOL WINAPI FindNextFileW(HANDLE handle, Win32FindDataW* data) {
    return data != nullptr && findNext(handle, data, true) ? kTrue : kFalse;
}
extern "C" BOOL WINAPI FindClose(HANDLE handle) {
    if (g_findHandles.erase(handle) == 0) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    delete static_cast<FindState*>(handle);
    return kTrue;
}

struct FileAttributeDataW {
    DWORD attributes = 0;
    std::uint64_t creation = 0;
    std::uint64_t lastAccess = 0;
    std::uint64_t lastWrite = 0;
    DWORD sizeHigh = 0;
    DWORD sizeLow = 0;
};

extern "C" BOOL WINAPI GetFileAttributesExW(const std::uint16_t* name, int, void* data) {
    if (name == nullptr || data == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const std::string path = resolveOverlayPath(winPathToLinux(toUtf8Ptr(name)));
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    auto* out = static_cast<FileAttributeDataW*>(data);
    out->attributes = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    out->creation = fileTimeFromUnix(st.st_ctime);
    out->lastAccess = fileTimeFromUnix(st.st_atime);
    out->lastWrite = fileTimeFromUnix(st.st_mtime);
    out->sizeHigh = static_cast<DWORD>(static_cast<std::uint64_t>(st.st_size) >> 32);
    out->sizeLow = static_cast<DWORD>(st.st_size);
    return kTrue;
}

extern "C" int WINAPI OpenFile(const char* name, void* of, DWORD mode) {
    (void)of;
    (void)mode;
    const std::string path = name == nullptr ? std::string() : resolveOverlayPath(winPathToLinux(name));
    const int fd = name == nullptr ? -1 : ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        setErrorFromErrno();
        return -1;
    }
    return fd;
}

// --- console / std handles -------------------------------------------------------

extern "C" HANDLE WINAPI GetStdHandle(DWORD which) {
    switch (which) {
    case static_cast<DWORD>(-10): return &g_stdIn;
    case static_cast<DWORD>(-11): return &g_stdOut;
    case static_cast<DWORD>(-12): return &g_stdErr;
    default: setError(kErrorInvalidParameter); return invalidHandle();
    }
}

extern "C" BOOL WINAPI SetStdHandle(DWORD which, HANDLE handle) {
    FileObject* target = which == static_cast<DWORD>(-10) ? &g_stdIn
                             : which == static_cast<DWORD>(-11) ? &g_stdOut
                             : which == static_cast<DWORD>(-12) ? &g_stdErr
                                                                : nullptr;
    if (target == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const int fd = fdOf(handle);
    if (fd < 0) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    target->fd = fd;
    return kTrue;
}

extern "C" BOOL WINAPI GetConsoleMode(HANDLE handle, DWORD* mode) {
    const int fd = fdOf(handle);
    if (fd < 0 || mode == nullptr) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    *mode = 0x0007;
    return kTrue;
}

extern "C" BOOL WINAPI WriteConsoleA(HANDLE handle, const void* buffer, DWORD chars, DWORD* written,
                                     void*) {
    (void)written;
    const int fd = fdOf(handle);
    if (fd < 0 || buffer == nullptr) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    const ssize_t done = ::write(fd, buffer, chars);
    if (written != nullptr) {
        *written = done > 0 ? static_cast<DWORD>(done) : 0;
    }
    return done >= 0 ? kTrue : kFalse;
}

extern "C" BOOL WINAPI WriteConsoleW(HANDLE handle, const std::uint16_t* buffer, DWORD chars,
                                     DWORD* written, void*) {
    if (buffer == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const std::u16string wide(reinterpret_cast<const char16_t*>(buffer),
                              reinterpret_cast<const char16_t*>(buffer) + chars);
    const std::string utf8 = wideToUtf8(wide);
    return WriteConsoleA(handle, utf8.data(), static_cast<DWORD>(utf8.size()), written, nullptr);
}

extern "C" BOOL WINAPI ReadConsoleW(HANDLE, void*, DWORD, DWORD* read, void*) {
    if (read != nullptr) {
        *read = 0;
    }
    return kFalse;
}

extern "C" DWORD WINAPI GetConsoleCP() { return 437; }
extern "C" DWORD WINAPI GetConsoleOutputCP() { return 65001; }
extern "C" DWORD WINAPI GetACP() { return 1252; }
extern "C" DWORD WINAPI GetOEMCP() { return 437; }

extern "C" BOOL WINAPI IsValidCodePage(DWORD codePage) {
    switch (codePage) {
    case 0: case 1: case 437: case 850: case 932: case 936: case 949: case 950:
    case 1252: case 20127: case 65001:
        return kTrue;
    default:
        return kFalse;
    }
}

// --- strings / codepages ----------------------------------------------------------

extern "C" int WINAPI lstrlenA(const char* text) {
    if (text == nullptr) return 0;
    int n = 0;
    while (text[n] != '\0') ++n;
    return n;
}
extern "C" int WINAPI CompareFileTime(const std::uint64_t* a, const std::uint64_t* b) {
    if (a == nullptr || b == nullptr) return 0;
    if (*a < *b) return -1;
    if (*a > *b) return 1;
    return 0;
}
extern "C" BOOL WINAPI GetFileTime(HANDLE handle, std::uint64_t* creation, std::uint64_t* access,
                                   std::uint64_t* write) {
    const int fd = fdOf(handle);
    if (fd < 0) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    if (creation != nullptr) *creation = fileTimeFromUnix(st.st_ctime);
    if (access != nullptr) *access = fileTimeFromUnix(st.st_atime);
    if (write != nullptr) *write = fileTimeFromUnix(st.st_mtime);
    return kTrue;
}
extern "C" DWORD WINAPI QueueUserAPC(void*, HANDLE, std::uintptr_t) { return 1; }
extern "C" int WINAPI lstrlenW(const std::uint16_t* text) {
    return text == nullptr ? 0 : static_cast<int>(toWidePtr(text).size());
}
extern "C" char* WINAPI lstrcpyA(char* dst, const char* src) {
    if (dst == nullptr) return nullptr;
    if (src != nullptr) {
        std::size_t i = 0;
        for (; src[i] != '\0'; ++i) dst[i] = src[i];
        dst[i] = '\0';
    } else {
        dst[0] = '\0';
    }
    return dst;
}
extern "C" char* WINAPI lstrcatA(char* dst, const char* src) {
    if (dst == nullptr) return nullptr;
    const std::size_t n = static_cast<std::size_t>(lstrlenA(dst));
    if (src != nullptr) lstrcpyA(dst + n, src);
    return dst;
}
extern "C" int WINAPI lstrcmpA(const char* a, const char* b) {
    if (a == nullptr || b == nullptr) return a == b ? 0 : (a == nullptr ? -1 : 1);
    while (*a != '\0' && *a == *b) { ++a; ++b; }
    return static_cast<unsigned char>(*a) < static_cast<unsigned char>(*b) ? -1
         : static_cast<unsigned char>(*a) > static_cast<unsigned char>(*b) ? 1 : 0;
}
extern "C" int WINAPI lstrcmpiA(const char* a, const char* b) {
    const int cmp = ::strcasecmp(a == nullptr ? "" : a, b == nullptr ? "" : b);
    return cmp < 0 ? -1 : cmp > 0 ? 1 : 0;
}

extern "C" BOOL WINAPI GetStringTypeA(DWORD, const char* src, int length, std::uint16_t* out) {
    if (src == nullptr || out == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const int n = length < 0 ? static_cast<int>(std::strlen(src)) : length;
    for (int i = 0; i < n; ++i) {
        out[i] = 0;
    }
    return kTrue;
}
extern "C" BOOL WINAPI GetStringTypeW(DWORD, const std::uint16_t* src, int length,
                                      std::uint16_t* out) {
    if (src == nullptr || out == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const int n = length < 0 ? static_cast<int>(toWidePtr(src).size()) : length;
    for (int i = 0; i < n; ++i) {
        out[i] = 0;
    }
    return kTrue;
}

extern "C" int WINAPI LCMapStringA(DWORD locale, DWORD flags, const char* src, int srcLen,
                                   char* dst, int dstLen) {
    (void)locale;
    if (src == nullptr || dst == nullptr) {
        setError(kErrorInvalidParameter);
        return 0;
    }
    const int n = srcLen < 0 ? static_cast<int>(std::strlen(src)) + 1 : srcLen;
    if (dstLen > 0 && n > dstLen) {
        setError(kErrorInsufficientBuffer);
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if ((flags & 0x100u) != 0 && c != 0) c = static_cast<unsigned char>(std::tolower(c));
        if ((flags & 0x200u) != 0 && c != 0) c = static_cast<unsigned char>(std::toupper(c));
        dst[i] = static_cast<char>(c);
    }
    return n;
}

extern "C" int WINAPI LCMapStringW(DWORD locale, DWORD flags, const std::uint16_t* src, int srcLen,
                                   std::uint16_t* dst, int dstLen) {
    (void)locale;
    if (src == nullptr || dst == nullptr) {
        setError(kErrorInvalidParameter);
        return 0;
    }
    std::u16string text = toWidePtr(src);
    const int n = srcLen < 0 ? static_cast<int>(text.size()) + 1 : srcLen;
    if (dstLen > 0 && n > dstLen) {
        setError(kErrorInsufficientBuffer);
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        char16_t c = i < static_cast<int>(text.size()) ? text[static_cast<std::size_t>(i)] : 0;
        if ((flags & 0x100u) != 0 && c != 0 && c < 128) c = static_cast<char16_t>(std::tolower(c));
        if ((flags & 0x200u) != 0 && c != 0 && c < 128) c = static_cast<char16_t>(std::toupper(c));
        dst[i] = c;
    }
    return n;
}

extern "C" int WINAPI FoldStringW(DWORD, const std::uint16_t* src, int srcLen, std::uint16_t* dst,
                                  int dstLen) {
    return LCMapStringW(0, 0, src, srcLen, dst, dstLen);
}

extern "C" int WINAPI CompareStringA(DWORD, DWORD flags, const char* a, int aLen, const char* b,
                                     int bLen) {
    const std::string sa(a == nullptr ? "" : a, aLen < 0 ? (a == nullptr ? 0 : std::strlen(a)) : static_cast<std::size_t>(aLen));
    const std::string sb(b == nullptr ? "" : b, bLen < 0 ? (b == nullptr ? 0 : std::strlen(b)) : static_cast<std::size_t>(bLen));
    const int cmp = (flags & 1u) ? ::strcasecmp(sa.c_str(), sb.c_str()) : ::strcmp(sa.c_str(), sb.c_str());
    return cmp < 0 ? 1 : cmp > 0 ? 3 : 2; // LESS_THAN / GREATER_THAN / EQUAL
}

extern "C" int WINAPI CompareStringW(DWORD, DWORD flags, const std::uint16_t* a, int aLen,
                                     const std::uint16_t* b, int bLen) {
    std::u16string sa = toWidePtr(a), sb = toWidePtr(b);
    if (aLen >= 0) sa.resize(static_cast<std::size_t>(aLen));
    if (bLen >= 0) sb.resize(static_cast<std::size_t>(bLen));
    const std::string na = wideToAnsi(sa, 1252), nb = wideToAnsi(sb, 1252);
    const int cmp = (flags & 1u) ? ::strcasecmp(na.c_str(), nb.c_str()) : ::strcmp(na.c_str(), nb.c_str());
    return cmp < 0 ? 1 : cmp > 0 ? 3 : 2;
}

extern "C" int WINAPI MultiByteToWideChar(DWORD codePage, DWORD, const char* from, int fromBytes,
                                          std::uint16_t* to, int toChars) {
    if (from == nullptr) {
        setError(kErrorInvalidParameter);
        return 0;
    }
    const bool terminated = fromBytes < 0;
    const std::string text(from, terminated ? std::strlen(from) : static_cast<std::size_t>(fromBytes));
    std::u16string wide = ansiToWide(text, codePage);
    if (terminated) {
        wide.push_back(0);
    }
    const DWORD needed = static_cast<DWORD>(wide.size());
    if (to == nullptr) {
        return static_cast<int>(needed);
    }
    if (toChars > 0 && static_cast<DWORD>(toChars) < needed) {
        if (!wide.empty()) {
            std::memcpy(to, wide.data(), static_cast<std::size_t>(toChars) * sizeof(char16_t));
        }
        setError(kErrorInsufficientBuffer);
        return 0;
    }
    if (!wide.empty()) {
        std::memcpy(to, wide.data(), wide.size() * sizeof(char16_t));
    }
    return static_cast<int>(needed);
}

extern "C" int WINAPI WideCharToMultiByte(DWORD codePage, DWORD, const std::uint16_t* from,
                                          int fromChars, char* to, int toBytes, const char*,
                                          BOOL* usedDefaultChar) {
    if (from == nullptr) {
        setError(kErrorInvalidParameter);
        return 0;
    }
    const bool terminated = fromChars < 0;
    std::u16string wide = toWidePtr(from);
    if (!terminated) {
        wide.resize(static_cast<std::size_t>(fromChars));
    }
    if (usedDefaultChar != nullptr) {
        *usedDefaultChar = kFalse;
    }
    std::string bytes = wideToAnsi(wide, codePage);
    if (terminated) {
        bytes.push_back('\0');
    }
    const DWORD needed = static_cast<DWORD>(bytes.size());
    if (to == nullptr) {
        return static_cast<int>(needed);
    }
    if (toBytes > 0 && static_cast<DWORD>(toBytes) < needed) {
        std::memcpy(to, bytes.data(), static_cast<std::size_t>(toBytes));
        setError(kErrorInsufficientBuffer);
        return 0;
    }
    if (!bytes.empty()) {
        std::memcpy(to, bytes.data(), bytes.size());
    }
    return static_cast<int>(needed);
}

extern "C" BOOL WINAPI GetCPInfo(DWORD codePage, void* info) {
    if (info == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    auto* out = static_cast<unsigned char*>(info);
    std::memset(out, 0, 16);
    const DWORD cp = codePage == 0 ? 1252 : codePage;
    if (cp == 65001 || cp == 1252 || cp == 437 || cp == 850 || cp == 932 || cp == 936 || cp == 949 || cp == 950) {
        *reinterpret_cast<DWORD*>(out) = cp == 65001 ? 4 : (cp >= 932 ? 2 : 1);
        return kTrue;
    }
    setError(65001);
    return kFalse;
}

// --- environment --------------------------------------------------------------------

std::string g_envBlockA;
std::u16string g_envBlockW;

extern "C" char* WINAPI GetEnvironmentStringsA() {
    g_envBlockA.clear();
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        g_envBlockA += *e;
        g_envBlockA.push_back('\0');
    }
    g_envBlockA.push_back('\0');
    return g_envBlockA.data();
}

extern "C" std::uint16_t* WINAPI GetEnvironmentStringsW() {
    (void)GetEnvironmentStringsA();
    g_envBlockW = ansiToWide(g_envBlockA, 1252);
    return reinterpret_cast<std::uint16_t*>(g_envBlockW.data());
}

extern "C" BOOL WINAPI FreeEnvironmentStringsA(char*) { return kTrue; }
extern "C" BOOL WINAPI FreeEnvironmentStringsW(std::uint16_t*) { return kTrue; }

extern "C" DWORD WINAPI GetEnvironmentVariableA(const char* name, char* buffer, DWORD size) {
    if (name == nullptr) {
        setError(kErrorInvalidParameter);
        return 0;
    }
    const char* value = std::getenv(name);
    if (value == nullptr) {
        setError(203); // ERROR_ENVVAR_NOT_FOUND
        return 0;
    }
    return copyToBuffer(buffer, size, value, false);
}

extern "C" BOOL WINAPI SetEnvironmentVariableA(const char* name, const char* value) {
    if (name == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const int rc = value == nullptr ? ::unsetenv(name) : ::setenv(name, value, 1);
    if (rc != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    return kTrue;
}

extern "C" DWORD WINAPI ExpandEnvironmentStringsA(const char* src, char* dst, DWORD dstSize) {
    if (src == nullptr) {
        setError(kErrorInvalidParameter);
        return 0;
    }
    std::string out;
    for (const char* p = src; *p != '\0';) {
        if (*p == '%') {
            const char* end = std::strchr(p + 1, '%');
            if (end != nullptr && end > p + 1) {
                const std::string name(p + 1, static_cast<std::size_t>(end - p - 1));
                if (const char* value = std::getenv(name.c_str())) {
                    out += value;
                    p = end + 1;
                    continue;
                }
            }
        }
        out.push_back(*p++);
    }
    return copyToBuffer(dst, dstSize, out);
}

// --- module / loader queries ---------------------------------------------------------

void* resolveKernel32(const ImportFunction& fn); // defined with the table below

// System modules that LInVx answers for (fully or partially). Any other
// LoadLibrary/GetModuleHandle name is treated as absent, matching a Windows
// install without that optional component (nvapi.dll, vendor SDKs, ...).
bool isKnownNativeModule(std::string_view name) {
    static const std::unordered_set<std::string> kKnown = {
        "kernel32.dll", "kernelbase.dll", "ntdll.dll", "psapi.dll", "winmm.dll",
        "user32.dll", "gdi32.dll", "advapi32.dll", "shell32.dll", "shlwapi.dll",
        "ole32.dll", "oleaut32.dll", "wintrust.dll", "crypt32.dll", "mscoree.dll",
        "ddraw.dll", "dsound.dll", "dinput8.dll", "d3d9.dll", "d3d11.dll", "dxgi.dll",
        "powrprof.dll", "xinput9_1_0.dll", "xinput1_3.dll", "xinput1_4.dll", "xinput.dll",
        "version.dll", "setupapi.dll", "wininet.dll", "ws2_32.dll", "mswsock.dll",
        "imm32.dll", "comctl32.dll", "comdlg32.dll", "uxtheme.dll", "secur32.dll",
        "netapi32.dll", "iphlpapi.dll", "shfolder.dll",
    };
    return kKnown.contains(std::string(name));
}

extern "C" void* WINAPI GetModuleHandleA(const char* name) {
    void* handle = nullptr;
    if (name == nullptr) {
        handle = moduleHandleFor("");
    } else {
        std::string base = basenameLower(name);
        if (base.find('.') == std::string::npos) {
            base += ".dll";
        }
        if (isKnownNativeModule(base)) {
            handle = moduleHandleFor(base);
        } else if (g_ctx.loader != nullptr) {
            for (const auto& image : g_ctx.loader->images()) {
                if (lower(image->path.filename().string()) == base) {
                    handle = image->base;
                    break;
                }
            }
        }
    }
    if (traceApiEnabled()) {
        std::fprintf(stderr, "linvx: GetModuleHandleA(%s) -> %p\n",
                     name == nullptr ? "(null)" : name, handle);
    }
    return handle;
}

extern "C" void* WINAPI GetModuleHandleW(const std::uint16_t* name) {
    return GetModuleHandleA(name == nullptr ? nullptr : toUtf8Ptr(name).c_str());
}

std::string modulePathFor(void* handle) {
    if (handle == nullptr) {
        if (g_ctx.loader != nullptr && !g_ctx.loader->images().empty()) {
            return toWinSlashes(g_ctx.loader->images().front()->path.string());
        }
        return toWinSlashes(g_ctx.exePath.string());
    }
    if (g_ctx.loader != nullptr) {
        for (const auto& image : g_ctx.loader->images()) {
            if (image->base == handle) {
                return toWinSlashes(image->path.string());
            }
        }
    }
    const std::string dll = dllNameForModule(handle);
    if (!dll.empty()) {
        return "C:\\Windows\\System32\\" + dll;
    }
    return {};
}

extern "C" DWORD WINAPI GetModuleFileNameA(HANDLE handle, char* buffer, DWORD size) {
    const std::string path = modulePathFor(handle);
    if (traceApiEnabled()) {
        std::fprintf(stderr, "linvx: GetModuleFileNameA(%p) -> %zu [%s]\n", handle, path.size() + 1, path.c_str());
    }
    if (path.empty()) {
        setError(kErrorModNotFound);
        return 0;
    }
    return copyToBuffer(buffer, size, path, false);
}

extern "C" DWORD WINAPI GetModuleFileNameW(HANDLE handle, std::uint16_t* buffer, DWORD chars) {
    const std::string path = modulePathFor(handle);
    if (traceApiEnabled()) {
        std::fprintf(stderr, "linvx: GetModuleFileNameW(%p) -> %zu [%s]\n", handle, path.size() + 1, path.c_str());
    }
    if (path.empty()) {
        setError(kErrorModNotFound);
        return 0;
    }
    return copyToWideBuffer(buffer, chars, utf8ToWide(path), false);
}

// PSAPI functions that moved into kernel32 on Vista+.
extern "C" BOOL WINAPI EnumProcesses(DWORD* pids, DWORD cb, DWORD* needed) {
    constexpr DWORD kCount = 3;
    if (needed != nullptr) *needed = kCount * sizeof(DWORD);
    if (pids == nullptr) return kFalse;
    const DWORD list[kCount] = {static_cast<DWORD>(::getpid()), 0x1001, 0x1002};
    const DWORD capacity = cb / sizeof(DWORD);
    const DWORD n = capacity < kCount ? capacity : kCount;
    for (DWORD i = 0; i < n; ++i) pids[i] = list[i];
    return kTrue;
}

extern "C" BOOL WINAPI K32EnumProcesses(DWORD* pids, DWORD cb, DWORD* needed) {
    return EnumProcesses(pids, cb, needed);
}

struct PerformanceInfo {
    DWORD cb = 0;
    std::uintptr_t commitTotal = 0, commitLimit = 0, commitPeak = 0;
    std::uintptr_t physicalTotal = 0, physicalAvailable = 0, systemCache = 0;
    std::uintptr_t kernelTotal = 0, kernelPaged = 0, kernelNonpaged = 0, pageSize = 0;
    DWORD pageCount = 0, handleCount = 0, processCount = 0, threadCount = 0;
};

extern "C" BOOL WINAPI GetPerformanceInfo(PerformanceInfo* info, DWORD cb) {
    if (info == nullptr || cb != sizeof(PerformanceInfo)) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    struct sysinfo si {};
    ::sysinfo(&si);
    const std::uintptr_t pageSize = static_cast<std::uintptr_t>(::sysconf(_SC_PAGESIZE));
    const std::uintptr_t unit = si.mem_unit != 0 ? si.mem_unit : 1;
    const std::uintptr_t total = static_cast<std::uintptr_t>(si.totalram) * unit / pageSize;
    const std::uintptr_t freePages = static_cast<std::uintptr_t>(si.freeram) * unit / pageSize;
    PerformanceInfo out{};
    out.cb = cb;
    out.commitTotal = static_cast<std::uintptr_t>(si.totalram - si.freeram) * unit / pageSize;
    out.commitLimit = total;
    out.commitPeak = total;
    out.physicalTotal = total;
    out.physicalAvailable = freePages;
    out.systemCache = static_cast<std::uintptr_t>(si.bufferram) * unit / pageSize;
    out.kernelTotal = 0;
    out.kernelPaged = 0;
    out.kernelNonpaged = 0;
    out.pageSize = pageSize;
    out.pageCount = total;
    out.handleCount = 0;
    out.processCount = 1;
    out.threadCount = static_cast<DWORD>(si.procs);
    *info = out;
    return kTrue;
}

extern "C" BOOL WINAPI K32GetPerformanceInfo(PerformanceInfo* info, DWORD cb) {
    return GetPerformanceInfo(info, cb);
}

bool isCurrentProcessHandle(HANDLE process) {
    return process == nullptr || process == GetCurrentProcess();
}

// Path reported for synthetic process entries (see OpenProcess).
std::string fakeProcessModulePath(HANDLE process) {
    const auto value = reinterpret_cast<std::uintptr_t>(process);
    if (value == 0x51000001u) {
        return "C:\\Program Files\\Rockstar Games\\Grand Theft Auto IV\\LaunchGTAIV.exe";
    }
    if (value == 0x51000002u) {
        return "C:\\Program Files\\Rockstar Games\\Social Club\\RGSC.exe";
    }
    return {};
}

extern "C" BOOL WINAPI K32EnumProcessModules(HANDLE process, void** modules, DWORD cb,
                                             DWORD* needed) {
    if (!isCurrentProcessHandle(process)) {
        const std::string path = fakeProcessModulePath(process);
        if (path.empty()) {
            setError(kErrorInvalidParameter);
            return kFalse;
        }
        if (needed != nullptr) *needed = sizeof(void*);
        if (modules != nullptr && cb >= sizeof(void*)) {
            modules[0] = reinterpret_cast<void*>(
                reinterpret_cast<std::uintptr_t>(process) + 0x100000); // fake module handle
        }
        return kTrue;
    }
    const std::vector<void*> bases = loadedModuleBases();
    if (needed != nullptr) {
        *needed = static_cast<DWORD>(bases.size() * sizeof(void*));
    }
    if (modules == nullptr) {
        return kTrue;
    }
    const std::size_t count = std::min<std::size_t>(bases.size(), cb / sizeof(void*));
    for (std::size_t i = 0; i < count; ++i) {
        modules[i] = bases[i];
    }
    return kTrue;
}

extern "C" DWORD WINAPI K32GetModuleFileNameExA(HANDLE process, void* module, char* buffer,
                                                DWORD size) {
    if (buffer == nullptr || size == 0) {
        return 0;
    }
    std::string path;
    if (isCurrentProcessHandle(process)) {
        path = modulePathForHandle(module);
    } else {
        path = fakeProcessModulePath(process);
    }
    if (path.empty()) {
        setError(kErrorModNotFound);
        return 0;
    }
    return copyToBuffer(buffer, size, path);
}

extern "C" DWORD WINAPI K32GetModuleFileNameExW(HANDLE process, void* module,
                                                std::uint16_t* buffer, DWORD chars) {
    if (buffer == nullptr || chars == 0) {
        return 0;
    }
    std::string path;
    if (isCurrentProcessHandle(process)) {
        path = modulePathForHandle(module);
    } else {
        path = fakeProcessModulePath(process);
    }
    if (path.empty()) {
        setError(kErrorModNotFound);
        return 0;
    }
    return copyToWideBuffer(buffer, chars, utf8ToWide(path));
}

extern "C" HANDLE WINAPI LoadLibraryA(const char* name) {
    if (traceApiEnabled()) {
        std::fprintf(stderr, "linvx: LoadLibraryA(%s)\n", name == nullptr ? "(null)" : name);
    }
    if (name == nullptr) {
        setError(kErrorInvalidParameter);
        return nullptr;
    }
    std::string base = basenameLower(name);
    if (base.find('.') == std::string::npos) {
        base += ".dll";
    }
    // A sibling DLL next to the executable is loaded for real: mapped, imports
    // bound, exports usable through GetProcAddress.
    if (g_ctx.loader != nullptr) {
        std::error_code ec;
        const auto dir = g_ctx.exePath.parent_path();
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            if (lower(entry.path().filename().string()) != base) {
                continue;
            }
            auto loaded = g_ctx.loader->load(entry.path());
            if (!loaded) {
                std::fprintf(stderr, "linvx: LoadLibraryA(%s): %s\n", name, loaded.error().c_str());
                setError(kErrorModNotFound);
                return nullptr;
            }
            return (*loaded)->base;
        }
    }
    if (isKnownNativeModule(base)) {
        return moduleHandleFor(base);
    }
    setError(kErrorModNotFound);
    return nullptr;
}

extern "C" HANDLE WINAPI LoadLibraryW(const std::uint16_t* name) {
    return name == nullptr ? nullptr : LoadLibraryA(toUtf8Ptr(name).c_str());
}

extern "C" HANDLE WINAPI LoadLibraryExA(const char* name, HANDLE, DWORD) {
    return LoadLibraryA(name);
}

extern "C" HANDLE WINAPI LoadLibraryExW(const std::uint16_t* name, HANDLE, DWORD) {
    return LoadLibraryW(name);
}

extern "C" BOOL WINAPI FreeLibrary(HANDLE) { return kTrue; }
extern "C" BOOL WINAPI DisableThreadLibraryCalls(HANDLE) { return kTrue; }

extern "C" void* WINAPI GetProcAddress(HANDLE module, const char* procName) {
    if (module == nullptr || procName == nullptr) {
        setError(kErrorInvalidParameter);
        return nullptr;
    }
    const std::string dll = dllNameForModule(module);
    if (traceApiEnabled()) {
        std::fprintf(stderr, "linvx: GetProcAddress(module %p = %s, %s)\n", module,
                     dll.empty() ? "?" : dll.c_str(), procName);
    }
    ImportFunction wanted;
    const auto raw = reinterpret_cast<std::uintptr_t>(procName);
    if ((raw >> 16) == 0) { // MAKEINTRESOURCE ordinal form
        wanted.ordinal = static_cast<std::uint16_t>(raw);
    } else {
        wanted.name = procName;
    }
    if (g_ctx.loader != nullptr) {
        for (const auto& image : g_ctx.loader->images()) {
            if (image->base == module) {
                if (const ExportFunction* found = image->findExport(wanted)) {
                    return image->atRva(found->rva);
                }
            }
        }
    }
    if (!dll.empty()) {
        if (void* fn = ::linvx::win32::resolve(dll, wanted)) {
            return g_ctx.wrapNative ? makeNativeTrampoline(fn) : fn;
        }
    }
    // Dynamic export queries must return NULL on Windows when the export is
    // absent. Mods and loaders use these probes for capability detection; a
    // missing-import stub here would look like a real export.
    setError(kErrorProcNotFound);
    return nullptr;
}

extern "C" char* WINAPI GetCommandLineA() {
    static std::string line = g_ctx.commandLine.empty() ? g_ctx.exePath.string() : g_ctx.commandLine;
    return line.data();
}

extern "C" std::uint16_t* WINAPI GetCommandLineW() {
    static std::u16string line = utf8ToWide(
        g_ctx.commandLine.empty() ? g_ctx.exePath.string() : g_ctx.commandLine);
    return reinterpret_cast<std::uint16_t*>(line.data());
}

// --- singly linked lists (SLIST): 32-bit header is a plain pointer -------------

extern "C" void WINAPI InitializeSListHead(volatile std::uintptr_t* list) {
    *list = 0;
}
extern "C" void* WINAPI InterlockedPushEntrySList(volatile std::uintptr_t* list, void* entry) {
    void* previous = reinterpret_cast<void*>(*list);
    *reinterpret_cast<void**>(entry) = previous;
    while (__sync_val_compare_and_swap(list, reinterpret_cast<std::uintptr_t>(previous),
                                      reinterpret_cast<std::uintptr_t>(entry)) !=
           reinterpret_cast<std::uintptr_t>(previous)) {
        previous = reinterpret_cast<void*>(*list);
        *reinterpret_cast<void**>(entry) = previous;
    }
    return previous;
}
extern "C" void* WINAPI InterlockedPopEntrySList(volatile std::uintptr_t* list) {
    std::uintptr_t head = *list;
    while (head != 0) {
        void* next = *reinterpret_cast<void**>(head);
        if (__sync_val_compare_and_swap(list, head, reinterpret_cast<std::uintptr_t>(next)) == head) {
            return reinterpret_cast<void*>(head);
        }
        head = *list;
    }
    return nullptr;
}
extern "C" void* WINAPI InterlockedFlushSList(volatile std::uintptr_t* list) {
    return reinterpret_cast<void*>(__sync_lock_test_and_set(list, 0));
}
extern "C" std::uint16_t WINAPI QueryDepthSList(volatile std::uintptr_t* list) {
    std::uint16_t depth = 0;
    for (auto* entry = reinterpret_cast<void*>(*list); entry != nullptr && depth < 0xffff;
         entry = *static_cast<void**>(entry)) {
        ++depth;
    }
    return depth;
}

extern "C" void WINAPI GetStartupInfoA(void* startupInfo) {
    if (startupInfo == nullptr) {
        return;
    }
    std::memset(startupInfo, 0, 68);
    *static_cast<DWORD*>(startupInfo) = 68;
}

extern "C" void WINAPI GetStartupInfoW(void* startupInfo) { GetStartupInfoA(startupInfo); }

extern "C" int WINAPI GetLocaleInfoA(DWORD, DWORD, char* buffer, int size) {
    return static_cast<int>(copyToBuffer(buffer, static_cast<DWORD>(size), "en-US"));
}

extern "C" DWORD WINAPI GetUserDefaultLangID() { return 0x0409; }
extern "C" DWORD WINAPI GetUserDefaultUILanguage() { return 0x0409; }

extern "C" void* WINAPI EncodePointer(void* pointer) { return pointer; }
extern "C" void* WINAPI DecodePointer(void* pointer) { return pointer; }

extern "C" BOOL WINAPI IsDebuggerPresent() { return kFalse; }

extern "C" BOOL WINAPI IsWow64Process(HANDLE, BOOL* wow64Process) {
    if (wow64Process != nullptr) {
        *wow64Process = kFalse; // LInVx presents a native 32-bit Windows process
    }
    return kTrue;
}
extern "C" BOOL WINAPI IsProcessorFeaturePresent(DWORD feature) {
    // x86 feature bits (PF_*): report what a modern AMD/Intel x86-64 has.
    switch (feature) {
    case 2:  // PF_COMPARE_EXCHANGE_DOUBLE
    case 3:  // PF_MMX_INSTRUCTIONS_AVAILABLE
    case 6:  // PF_XMMI_INSTRUCTIONS_AVAILABLE (SSE)
    case 8:  // PF_RDTSC_INSTRUCTION_AVAILABLE
    case 9:  // PF_PAE_ENABLED
    case 10: // PF_XMMI64_INSTRUCTIONS_AVAILABLE (SSE2)
    case 11: // PF_SSE_DAZ_MODE_AVAILABLE
    case 12: // PF_NX_ENABLED
    case 13: // PF_SSE3_INSTRUCTIONS_AVAILABLE
    case 14: // PF_COMPARE_EXCHANGE128
    case 15: // PF_COMPARE64_EXCHANGE128
    case 17: // PF_XSAVE_ENABLED
        return kTrue;
    default:
        return kFalse;
    }
}

extern "C" DWORD WINAPI GetSystemDefaultLCID() { return 0x0409; }
extern "C" DWORD WINAPI GetUserDefaultLCID() { return 0x0409; }
extern "C" DWORD WINAPI GetThreadLocale() { return 0x0409; }
extern "C" DWORD WINAPI GetSystemDefaultLangID() { return 0x0409; }
extern "C" BOOL WINAPI IsValidLocale(DWORD, DWORD) { return kTrue; }
extern "C" int WINAPI EnumSystemLocalesA(void* callback, DWORD) {
    using LocaleEnumProc = BOOL(WINAPI*)(const char*);
    if (callback != nullptr) {
        reinterpret_cast<LocaleEnumProc>(callback)("0409");
    }
    return kTrue;
}
extern "C" int WINAPI EnumSystemLocalesW(void* callback, DWORD) {
    using LocaleEnumProc = BOOL(WINAPI*)(const std::uint16_t*);
    static const std::uint16_t kLocale[] = {0x30, 0x34, 0x30, 0x39, 0};
    if (callback != nullptr) {
        reinterpret_cast<LocaleEnumProc>(callback)(kLocale);
    }
    return kTrue;
}
extern "C" int WINAPI GetLocaleInfoW(DWORD, DWORD, std::uint16_t* buffer, int chars) {
    return static_cast<int>(copyToWideBuffer(buffer, static_cast<DWORD>(chars), utf8ToWide("en-US")));
}

extern "C" BOOL WINAPI GetModuleHandleExA(DWORD, const char* name, void** module) {
    if (module == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    // GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS (0x04): name is an address in the module.
    if (name == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const auto address = reinterpret_cast<std::uintptr_t>(name);
    if (g_ctx.loader != nullptr) {
        for (const auto& image : g_ctx.loader->images()) {
            const auto base = reinterpret_cast<std::uintptr_t>(image->base);
            if (address >= base && address < base + image->info.sizeOfImage) {
                *module = image->base;
                return kTrue;
            }
        }
    }
    *module = GetModuleHandleA(name);
    if (*module == nullptr) {
        setError(kErrorModNotFound);
        return kFalse;
    }
    return kTrue;
}

extern "C" BOOL WINAPI GetModuleHandleExW(DWORD flags, const std::uint16_t* name, void** module) {
    return GetModuleHandleExA(flags, name == nullptr ? nullptr : toUtf8Ptr(name).c_str(), module);
}

extern "C" BOOL WINAPI GetVersionExA(void* info) {
    if (info == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    auto* out = static_cast<unsigned char*>(info);
    const DWORD declared = *reinterpret_cast<DWORD*>(out);
    if (declared < 148) {
        setError(234); // ERROR_MORE_DATA-ish (invalid size)
        return kFalse;
    }
    std::memset(out, 0, std::min<DWORD>(declared, 156));
    *reinterpret_cast<DWORD*>(out) = declared;
    *reinterpret_cast<DWORD*>(out + 4) = 6;  // major
    *reinterpret_cast<DWORD*>(out + 8) = 1;  // minor (Windows 7)
    *reinterpret_cast<DWORD*>(out + 12) = 7601;
    *reinterpret_cast<DWORD*>(out + 16) = 2; // VER_PLATFORM_WIN32_NT
    if (declared >= 156) {
        *reinterpret_cast<std::uint16_t*>(out + 148) = 1; // service pack major
    }
    return kTrue;
}

extern "C" DWORD WINAPI GetFileVersionInfoSizeA(const char* name, DWORD*) {
    if (name == nullptr || ::access(winPathToLinux(name).c_str(), F_OK) != 0) {
        return 0;
    }
    return 52;
}

extern "C" BOOL WINAPI GetFileVersionInfoA(const char* name, DWORD, DWORD size, void* buffer) {
    if (name == nullptr || buffer == nullptr || size < 52 ||
        ::access(winPathToLinux(name).c_str(), F_OK) != 0) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::memset(buffer, 0, size);
    auto* words = static_cast<DWORD*>(buffer);
    words[0] = 0xFEEF04BD; // VS_FIXEDFILEINFO signature
    return kTrue;
}

extern "C" BOOL WINAPI VerQueryValueA(const void* block, const char* subBlock, void** buffer,
                                      unsigned* length) {
    if (block == nullptr || subBlock == nullptr || buffer == nullptr || length == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    if (std::strcmp(subBlock, "\\") != 0) {
        setError(317);
        return kFalse;
    }
    const auto* words = static_cast<const DWORD*>(block);
    if (words[0] != 0xFEEF04BD) {
        setError(317);
        return kFalse;
    }
    *buffer = const_cast<void*>(block);
    *length = 52;
    return kTrue;
}

// --- system info / time ---------------------------------------------------------------

struct WinSystemInfo {
    std::uint16_t architecture = 0;
    std::uint16_t reserved = 0;
    DWORD pageSize = 4096;
    void* minimumApplicationAddress = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x10000));
    void* maximumApplicationAddress = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x7ffeffff));
    std::uintptr_t activeProcessorMask = 0;
    DWORD numberOfProcessors = 1;
    DWORD processorType = 0;
    DWORD allocationGranularity = 65536;
    std::uint16_t processorLevel = 6;
    std::uint16_t processorRevision = 0;
};

extern "C" std::size_t WINAPI VirtualQueryEx(HANDLE process, const void* address,
                                             MemoryBasicInformation* info, std::size_t length) {
    if (process != GetCurrentProcess() && process != nullptr) {
        setError(kErrorInvalidParameter);
        return 0;
    }
    return VirtualQuery(address, info, length);
}

extern "C" void WINAPI GetSystemInfo(WinSystemInfo* info) {
    if (info == nullptr) {
        return;
    }
    *info = WinSystemInfo{};
    const long cores = ::sysconf(_SC_NPROCESSORS_ONLN);
    info->numberOfProcessors = static_cast<DWORD>(std::max(1L, cores));
    info->activeProcessorMask = cores >= 32 ? 0xffffffffu : ((1u << cores) - 1u);
    info->processorType = 8664;
    info->processorLevel = 6;
}

extern "C" DWORD WINAPI GetLogicalDrives() { return 0x0c; } // C: and D:
extern "C" void WINAPI GetSystemTime(WinSystemTime* out) {
    if (out == nullptr) return;
    const std::time_t now = std::time(nullptr);
    std::tm tm {};
    ::gmtime_r(&now, &tm);
    fillSystemTime(tm, *out, false);
    struct timespec ts {};
    clock_gettime(CLOCK_REALTIME, &ts);
    out->milliseconds = static_cast<std::uint16_t>(ts.tv_nsec / 1'000'000);
}

extern "C" void WINAPI GetLocalTime(WinSystemTime* out) {
    if (out == nullptr) return;
    const std::time_t now = std::time(nullptr);
    std::tm tm {};
    ::localtime_r(&now, &tm);
    fillSystemTime(tm, *out, true);
    struct timespec ts {};
    clock_gettime(CLOCK_REALTIME, &ts);
    out->milliseconds = static_cast<std::uint16_t>(ts.tv_nsec / 1'000'000);
}

extern "C" void WINAPI GetSystemTimeAsFileTime(std::uint64_t* out) {
    if (out == nullptr) return;
    struct timespec ts {};
    clock_gettime(CLOCK_REALTIME, &ts);
    *out = fileTimeFromUnix(ts.tv_sec) + static_cast<std::uint64_t>(ts.tv_nsec / 100);
}

extern "C" BOOL WINAPI SystemTimeToFileTime(const WinSystemTime* system, std::uint64_t* file) {
    if (system == nullptr || file == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::tm tm {};
    tm.tm_year = system->year - 1900;
    tm.tm_mon = system->month - 1;
    tm.tm_mday = system->day;
    tm.tm_hour = system->hour;
    tm.tm_min = system->minute;
    tm.tm_sec = system->second;
    tm.tm_isdst = -1;
    const std::time_t t = ::timegm(&tm);
    if (t == static_cast<std::time_t>(-1)) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    *file = fileTimeFromUnix(t) + static_cast<std::uint64_t>(system->milliseconds) * 10'000ULL;
    return kTrue;
}

extern "C" BOOL WINAPI FileTimeToSystemTime(const std::uint64_t* file, WinSystemTime* out) {
    if (file == nullptr || out == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const std::int64_t unix = static_cast<std::int64_t>(*file / 10'000'000ULL) - 11644473600LL;
    const std::time_t t = static_cast<std::time_t>(unix);
    std::tm tm {};
    ::gmtime_r(&t, &tm);
    fillSystemTime(tm, *out, false);
    out->milliseconds = static_cast<std::uint16_t>((*file / 10'000ULL) % 1000ULL);
    return kTrue;
}

extern "C" BOOL WINAPI FileTimeToLocalFileTime(const std::uint64_t* utc, std::uint64_t* local) {
    if (utc == nullptr || local == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const std::int64_t unix = static_cast<std::int64_t>(*utc / 10'000'000ULL) - 11644473600LL;
    const std::time_t t = static_cast<std::time_t>(unix);
    std::tm tm {};
    ::localtime_r(&t, &tm);
    const std::int64_t localUnix = ::mktime(&tm);
    *local = fileTimeFromUnix(localUnix) + (*utc % 10'000'000ULL);
    return kTrue;
}

extern "C" DWORD WINAPI GetTimeZoneInformation(void* info) {
    if (info != nullptr) {
        std::memset(info, 0, 44);
    }
    return 0; // TIME_ZONE_ID_UNKNOWN
}

extern "C" int WINAPI GetDateFormatA(DWORD, DWORD, const WinSystemTime* date, const char* format,
                                     char* buffer, int size) {
    const std::time_t t = date == nullptr ? std::time(nullptr) : [] {
        std::tm tm {};
        return std::time(nullptr);
    }();
    (void)date;
    std::tm tm {};
    ::localtime_r(&t, &tm);
    char tmp[128]{};
    const char* pattern = format != nullptr && format[0] != '\0' ? format : "%m/%d/%Y";
    std::strftime(tmp, sizeof(tmp), pattern, &tm);
    return static_cast<int>(copyToBuffer(buffer, static_cast<DWORD>(size), tmp));
}

extern "C" int WINAPI GetTimeFormatA(DWORD, DWORD, const WinSystemTime* time, const char* format,
                                     char* buffer, int size) {
    const std::time_t t = std::time(nullptr);
    std::tm tm {};
    ::localtime_r(&t, &tm);
    if (time != nullptr) {
        tm.tm_hour = time->hour;
        tm.tm_min = time->minute;
        tm.tm_sec = time->second;
    }
    char tmp[128]{};
    const char* pattern = format != nullptr && format[0] != '\0' ? format : "%H:%M:%S";
    std::strftime(tmp, sizeof(tmp), pattern, &tm);
    return static_cast<int>(copyToBuffer(buffer, static_cast<DWORD>(size), tmp));
}

extern "C" BOOL WINAPI GetSystemTimes(std::uint64_t* idle, std::uint64_t* kernel,
                                      std::uint64_t* user) {
    if (idle == nullptr || kernel == nullptr || user == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::ifstream stat("/proc/stat");
    std::string line;
    unsigned long long userTicks = 0, niceTicks = 0, systemTicks = 0, idleTicks = 0, iowaitTicks = 0;
    if (std::getline(stat, line) &&
        std::sscanf(line.c_str(), "cpu %llu %llu %llu %llu %llu", &userTicks, &niceTicks, &systemTicks,
                    &idleTicks, &iowaitTicks) >= 5) {
        const std::uint64_t userTotal = (userTicks + niceTicks) * 100000ULL;
        const std::uint64_t idleTotal = idleTicks * 100000ULL;
        const std::uint64_t total = userTotal + (systemTicks + iowaitTicks) * 100000ULL + idleTotal;
        *user = userTotal;
        *idle = idleTotal;
        *kernel = total > userTotal ? total - userTotal : 0;
        return kTrue;
    }
    return kFalse;
}

extern "C" int WINAPI CompareStringEx(const std::uint16_t*, DWORD flags, const std::uint16_t* a,
                                     int aLen, const std::uint16_t* b, int bLen, void*, void*,
                                     std::intptr_t) {
    return CompareStringW(0, flags, a, aLen, b, bLen);
}

extern "C" int WINAPI LCMapStringEx(const std::uint16_t*, DWORD flags, const std::uint16_t* src,
                                   int srcLen, std::uint16_t* dst, int dstLen, void*, void*,
                                   std::intptr_t) {
    return LCMapStringW(0, flags, src, srcLen, dst, dstLen);
}

extern "C" int WINAPI GetLocaleInfoEx(const std::uint16_t*, DWORD lcType, std::uint16_t* buffer,
                                     int chars) {
    return GetLocaleInfoW(0, lcType, buffer, chars);
}

extern "C" int WINAPI GetUserDefaultLocaleName(std::uint16_t* buffer, int chars) {
    const std::u16string name = u"en-US";
    if (buffer == nullptr || chars < static_cast<int>(name.size()) + 1) {
        return 0;
    }
    std::memcpy(buffer, name.data(), name.size() * sizeof(char16_t));
    buffer[name.size()] = 0;
    return static_cast<int>(name.size()) + 1;
}

extern "C" BOOL WINAPI IsValidLocaleName(const std::uint16_t*) { return kTrue; }

// --- INI profile APIs (GetPrivateProfile*) -----------------------------------

namespace {

std::string trimCopy(const std::string& text) {
    std::size_t begin = 0, end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t')) ++begin;
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) --end;
    return text.substr(begin, end - begin);
}

std::optional<std::string> readIniValue(const std::string& fileName, const std::string& section,
                                        const std::string& key) {
    std::ifstream file(winPathToLinux(fileName));
    if (!file) {
        return std::nullopt;
    }
    std::string line, currentSection;
    while (std::getline(file, line)) {
        const std::string trimmed = trimCopy(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#') {
            continue;
        }
        if (trimmed.front() == '[') {
            const std::size_t close = trimmed.find(']');
            currentSection = close == std::string::npos ? "" : trimCopy(trimmed.substr(1, close - 1));
            continue;
        }
        const std::size_t eq = trimmed.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        if (lower(currentSection) == lower(section) && lower(trimCopy(trimmed.substr(0, eq))) == lower(key)) {
            std::string value = trimCopy(trimmed.substr(eq + 1));
            const std::size_t comment = value.find(';');
            if (comment != std::string::npos) {
                value = trimCopy(value.substr(0, comment));
            }
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                value = value.substr(1, value.size() - 2);
            }
            return value;
        }
    }
    return std::nullopt;
}

} // namespace

extern "C" DWORD WINAPI GetPrivateProfileIntA(const char* section, const char* key, int defaultValue,
                                              const char* fileName) {
    if (section == nullptr || key == nullptr || fileName == nullptr) {
        return static_cast<DWORD>(defaultValue);
    }
    const auto value = readIniValue(fileName, section, key);
    if (!value) {
        return static_cast<DWORD>(defaultValue);
    }
    const long parsed = std::strtol(value->c_str(), nullptr, 0);
    return static_cast<DWORD>(parsed);
}

extern "C" DWORD WINAPI GetPrivateProfileIntW(const std::uint16_t* section, const std::uint16_t* key,
                                              int defaultValue, const std::uint16_t* fileName) {
    return GetPrivateProfileIntA(toUtf8Ptr(section).c_str(), toUtf8Ptr(key).c_str(), defaultValue,
                                 toUtf8Ptr(fileName).c_str());
}

extern "C" DWORD WINAPI GetPrivateProfileStringA(const char* section, const char* key,
                                                 const char* defaultValue, char* buffer,
                                                 DWORD bufferSize, const char* fileName) {
    std::string value;
    if (section != nullptr && key != nullptr && fileName != nullptr) {
        if (const auto found = readIniValue(fileName, section, key)) {
            value = *found;
        }
    }
    if (value.empty() && defaultValue != nullptr) {
        value = defaultValue;
    }
    if (buffer == nullptr || bufferSize == 0) {
        return static_cast<DWORD>(value.size());
    }
    const std::size_t copied = std::min<std::size_t>(value.size(), bufferSize - 1);
    std::memcpy(buffer, value.data(), copied);
    buffer[copied] = '\0';
    return static_cast<DWORD>(copied);
}

extern "C" DWORD WINAPI GetPrivateProfileStringW(const std::uint16_t* section,
                                                 const std::uint16_t* key,
                                                 const std::uint16_t* defaultValue,
                                                 std::uint16_t* buffer, DWORD bufferChars,
                                                 const std::uint16_t* fileName) {
    std::string value;
    if (section != nullptr && key != nullptr && fileName != nullptr) {
        if (const auto found = readIniValue(toUtf8Ptr(fileName), toUtf8Ptr(section), toUtf8Ptr(key))) {
            value = *found;
        }
    }
    if (value.empty() && defaultValue != nullptr) {
        value = toUtf8Ptr(defaultValue);
    }
    const std::u16string wide = utf8ToWide(value);
    const DWORD needed = static_cast<DWORD>(wide.size());
    if (buffer == nullptr || bufferChars == 0) {
        return needed;
    }
    const std::size_t copied = std::min<std::size_t>(wide.size(), bufferChars - 1);
    std::memcpy(buffer, wide.data(), copied * sizeof(char16_t));
    buffer[copied] = 0;
    return static_cast<DWORD>(copied);
}

extern "C" BOOL WINAPI WritePrivateProfileStringA(const char* section, const char* key,
                                                  const char* value, const char* fileName) {
    (void)section; (void)key; (void)value; (void)fileName;
    setError(2); // rewriting INI files is not implemented yet
    return kFalse;
}

extern "C" BOOL WINAPI WritePrivateProfileStringW(const std::uint16_t*, const std::uint16_t*,
                                                  const std::uint16_t*, const std::uint16_t*) {
    setError(2);
    return kFalse;
}

// --- misc / process ---------------------------------------------------------------------

extern "C" DWORD WINAPI SetErrorMode(DWORD mode) {
    static DWORD current = 0;
    const DWORD previous = current;
    current = mode;
    return previous;
}

extern "C" DWORD WINAPI GetSystemDirectoryA(char* buffer, DWORD size) {
    return copyToBuffer(buffer, size, "C:\\Windows\\System32");
}
extern "C" DWORD WINAPI GetWindowsDirectoryA(char* buffer, DWORD size) {
    return copyToBuffer(buffer, size, "C:\\Windows");
}

extern "C" void WINAPI RaiseException(DWORD code, DWORD, DWORD, const void*) {
    std::fprintf(stderr, "linvx: RaiseException(%#x)\n", code);
}

extern "C" void* WINAPI SetUnhandledExceptionFilter(void* filter) {
    static void* previous = nullptr;
    void* old = previous;
    previous = filter;
    return old;
}
extern "C" DWORD WINAPI UnhandledExceptionFilter(void*) { return 0; }
extern "C" void WINAPI RtlUnwind(void*, void*, void*, void*) {}
extern "C" void* WINAPI RtlGetCurrentPeb() { return processEnvironmentBlock(); }

// ntdll!mbstowcs is a cdecl C-runtime helper exported for compatibility.
extern "C" std::size_t linvx_mbstowcs(std::uint16_t* dst, const char* src, std::size_t count) {
    if (src == nullptr) {
        return static_cast<std::size_t>(-1);
    }
    const auto* p = reinterpret_cast<const unsigned char*>(src);
    std::size_t length = 0;
    while (p[length] != 0) {
        ++length;
    }
    if (dst == nullptr) {
        return length;
    }
    if (count == 0) {
        return 0;
    }
    const std::size_t copyCount = std::min(length, count);
    for (std::size_t i = 0; i < copyCount; ++i) {
        dst[i] = p[i];
    }
    if (copyCount < count) {
        dst[copyCount] = 0;
    }
    return copyCount;
}

struct FileMapping {
    void* base = nullptr;
    std::size_t length = 0;
    int fd = -1;
};

extern "C" BOOL WINAPI CreateProcessA(const char* app, char* cmdLine, void*, void*, BOOL, DWORD,
                                      void*, const char*, void*, void*) {
    setError(2); // spawning other processes is not implemented yet
    std::fprintf(stderr, "linvx: CreateProcessA not implemented (app=%s cmd=%s)\n",
                 app == nullptr ? "(null)" : app, cmdLine == nullptr ? "(null)" : cmdLine);
    return kFalse;
}

extern "C" BOOL WINAPI CreateProcessW(const std::uint16_t* app, std::uint16_t* cmdLine, void*, void*,
                                      BOOL, DWORD flags, void*, const std::uint16_t* cwd,
                                      void*, void*) {
    const std::string appUtf8 = app == nullptr ? "" : toUtf8Ptr(app);
    const std::string cmdUtf8 = cmdLine == nullptr ? "" : toUtf8Ptr(cmdLine);
    const std::string cwdUtf8 = cwd == nullptr ? "" : toUtf8Ptr(cwd);
    std::fprintf(stderr, "linvx: CreateProcessW not implemented (app=%s cmd=%s cwd=%s flags=0x%x)\n",
                 app == nullptr ? "(null)" : appUtf8.c_str(),
                 cmdLine == nullptr ? "(null)" : cmdUtf8.c_str(),
                 cwd == nullptr ? "(null)" : cwdUtf8.c_str(), flags);
    setError(2);
    return kFalse;
}

extern "C" DWORD WINAPI FormatMessageA(DWORD flags, const void* source, DWORD messageId,
                                       DWORD, char* buffer, DWORD size, void*) {
    (void)messageId;
    if (buffer == nullptr || size == 0) {
        setError(kErrorInvalidParameter);
        return 0;
    }
    std::string text;
    if ((flags & 0x0000'0400u) != 0 && source != nullptr) { // FROM_STRING
        text = static_cast<const char*>(source);
    }
    const DWORD written = copyToBuffer(buffer, size, text, false);
    return written;
}

// --- winmm (timing only for now) --------------------------------------------------------

extern "C" DWORD WINAPI timeGetTime() { return GetTickCount(); }
extern "C" DWORD WINAPI timeBeginPeriod(DWORD) { return 0; } // TIMERR_NOERROR
extern "C" DWORD WINAPI timeEndPeriod(DWORD) { return 0; }

// --- file mappings (approximate: one shared mapping per handle) ----------------

HandleSet g_mappingHandles;
std::unordered_map<void*, std::size_t> g_views;

extern "C" HANDLE WINAPI CreateFileMappingA(HANDLE file, void*, DWORD protection, DWORD sizeHigh,
                                            DWORD sizeLow, const char*) {
    const int fd = file == nullptr || file == invalidHandle() ? -1 : fdOf(file);
    std::size_t length = (static_cast<std::size_t>(sizeHigh) << 32) | sizeLow;
    if (length == 0 && fd >= 0) {
        struct stat st {};
        if (::fstat(fd, &st) == 0) {
            length = static_cast<std::size_t>(st.st_size);
        }
    }
    if (length == 0) {
        setError(kErrorInvalidParameter);
        return nullptr;
    }
    void* mapped = ::mmap(nullptr, length, PROT_READ | PROT_WRITE,
                          fd >= 0 ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS, fd, 0);
    if (mapped == MAP_FAILED) {
        setErrorFromErrno();
        return nullptr;
    }
    auto* obj = new FileMapping{mapped, length, fd};
    if (traceApiEnabled()) {
        std::fprintf(stderr, "linvx: CreateFileMappingA(fd=%d len=%zu) -> %p\n", fd, length, mapped);
    }
    (void)protection;
    g_mappingHandles.insert(obj);
    return obj;
}

extern "C" HANDLE WINAPI CreateFileMappingW(HANDLE file, void* security, DWORD protection,
                                             DWORD sizeHigh, DWORD sizeLow,
                                             const std::uint16_t* name) {
    const std::string utf8 = name == nullptr ? std::string{} : toUtf8Ptr(name);
    return CreateFileMappingA(file, security, protection, sizeHigh, sizeLow,
                              name == nullptr ? nullptr : utf8.c_str());
}

// GTA IV's 0x77c710 opens the 76-byte SMS communication block by name and
// copies it to 0x1524d00: {0, hwnd, 0, 0, 0xab52..0xab5d, ...}. Answer with a
// synthetic block advertising the in-process SMS window handler.
FileMapping* makeSmsLauncherMapping() {
    constexpr std::size_t kSmsBlockSize = 76;
    void* mapped = ::mmap(nullptr, kSmsBlockSize, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED) {
        setErrorFromErrno();
        return nullptr;
    }
    auto* words = static_cast<std::uint32_t*>(mapped);
    std::memset(words, 0, kSmsBlockSize);
    words[1] = kSmsLauncherWindow;
    for (std::uint32_t i = 0; i < 12; ++i) {
        words[4 + i] = 0xab52u + i;
    }
    auto* obj = new FileMapping{mapped, kSmsBlockSize, -1};
    g_mappingHandles.insert(obj);
    return obj;
}

extern "C" HANDLE WINAPI OpenFileMappingW(DWORD, BOOL, const std::uint16_t* name) {
    if (name != nullptr) {
        const std::string utf8 = toUtf8Ptr(name);
        if (utf8.find("SMS_") != std::string::npos) {
            if (traceApiEnabled()) {
                std::fprintf(stderr, "linvx: OpenFileMappingW(%s) -> synthetic SMS map\n",
                             utf8.c_str());
            }
            return makeSmsLauncherMapping();
        }
    }
    setError(2); // other named mappings are not shared between processes yet
    return nullptr;
}

extern "C" HANDLE WINAPI OpenFileMappingA(DWORD, BOOL, const char*) {
    setError(2);
    return nullptr;
}

extern "C" void* WINAPI MapViewOfFile(HANDLE mapping, DWORD, DWORD offsetHigh, DWORD offsetLow,
                                      std::size_t numBytes) {
    if (!g_mappingHandles.contains(mapping)) {
        setError(kErrorInvalidHandle);
        return nullptr;
    }
    auto* obj = static_cast<FileMapping*>(mapping);
    const std::size_t offset = (static_cast<std::size_t>(offsetHigh) << 32) | offsetLow;
    const std::size_t length = numBytes == 0 ? obj->length - offset : numBytes;
    if (traceApiEnabled()) {
        std::fprintf(stderr, "linvx: MapViewOfFile(fd=%d off=%zu len=%zu)\n", obj->fd, offset, length);
    }
    if (offset == 0 && numBytes == 0) {
        std::lock_guard lock(g_handleMu);
        g_views[obj->base] = obj->length;
        return obj->base;
    }
    void* mapped = ::mmap(nullptr, length, PROT_READ | PROT_WRITE,
                          obj->fd >= 0 ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS, obj->fd,
                          static_cast<off_t>(offset));
    if (mapped == MAP_FAILED) {
        setErrorFromErrno();
        return nullptr;
    }
    std::lock_guard lock(g_handleMu);
    g_views[mapped] = length;
    return mapped;
}

extern "C" BOOL WINAPI UnmapViewOfFile(const void* address) {
    std::size_t length = 0;
    {
        std::lock_guard lock(g_handleMu);
        auto it = g_views.find(const_cast<void*>(address));
        if (it == g_views.end()) {
            setError(kErrorInvalidParameter);
            return kFalse;
        }
        length = it->second;
        g_views.erase(it);
    }
    return ::munmap(const_cast<void*>(address), length) == 0 ? kTrue : kFalse;
}

extern "C" HANDLE WINAPI OpenEventA(DWORD, BOOL, const char* name) {
    // Present a pre-signaled named event for callers that expect it to exist
    // in-process.
    if (name != nullptr && std::string_view(name).rfind("v7_", 0) == 0) {
        if (traceApiEnabled()) {
            std::fprintf(stderr, "linvx: OpenEventA(%s) -> synthetic event\n", name);
        }
        return CreateEventA(nullptr, kTrue, kTrue, name);
    }
    setError(2); // other named events across processes are not implemented yet
    return nullptr;
}

extern "C" BOOL WINAPI SetFileTime(HANDLE handle, const std::uint64_t* creation,
                                   const std::uint64_t* lastAccess, const std::uint64_t* lastWrite) {
    const int fd = fdOf(handle);
    if (fd < 0) {
        setError(kErrorInvalidHandle);
        return kFalse;
    }
    const auto toTimespec = [](const std::uint64_t* ft, std::time_t fallback) {
        if (ft == nullptr) {
            return timespec{fallback, 0};
        }
        const std::int64_t unix = static_cast<std::int64_t>(*ft / 10'000'000ULL) - 11644473600LL;
        return timespec{static_cast<time_t>(unix),
                        static_cast<long>((*ft % 10'000'000ULL) * 100ULL)};
    };
    struct stat st {};
    ::fstat(fd, &st);
    struct timespec times[2] = {toTimespec(lastAccess, st.st_atime), toTimespec(lastWrite, st.st_mtime)};
    (void)creation;
    if (::futimens(fd, times) != 0) {
        setErrorFromErrno();
        return kFalse;
    }
    return kTrue;
}

extern "C" DWORD WINAPI SetHandleCount(DWORD) { return 1024; }

// --- resolver tables ---------------------------------------------------------------------

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

const std::unordered_map<std::string, void*>& kernel32Table() {
    static const std::unordered_map<std::string, void*> table = {
        {"CloseHandle", fnPtr(&CloseHandle)},
        {"CopyFileA", fnPtr(&CopyFileA)},
        {"CreateDirectoryA", fnPtr(&CreateDirectoryA)},
        {"CreateDirectoryW", fnPtr(&CreateDirectoryW)},
        {"CreateEventA", fnPtr(&CreateEventA)},
        {"CreateEventW", fnPtr(&CreateEventW)},
        {"CreateWaitableTimerA", fnPtr(&CreateWaitableTimerA)},
        {"CreateWaitableTimerW", fnPtr(&CreateWaitableTimerW)},
        {"CreateFileA", fnPtr(&CreateFileA)},
        {"CreateFileW", fnPtr(&CreateFileW)},
        {"CreateFileMappingA", fnPtr(&CreateFileMappingA)},
        {"CreateFileMappingW", fnPtr(&CreateFileMappingW)},
        {"CreateMutexA", fnPtr(&CreateMutexA)},
        {"CreateProcessA", fnPtr(&CreateProcessA)},
        {"CreateProcessW", fnPtr(&CreateProcessW)},
        {"CreateSemaphoreA", fnPtr(&CreateSemaphoreA)},
        {"CreateThread", fnPtr(&CreateThread)},
        {"CreateToolhelp32Snapshot", fnPtr(&CreateToolhelp32Snapshot)},
        {"DecodePointer", fnPtr(&DecodePointer)},
        {"DeleteCriticalSection", fnPtr(&DeleteCriticalSection)},
        {"DeleteFileA", fnPtr(&DeleteFileA)},
        {"DeleteFileW", fnPtr(&DeleteFileW)},
        {"DuplicateHandle", fnPtr(&DuplicateHandle)},
        {"EncodePointer", fnPtr(&EncodePointer)},
        {"EnterCriticalSection", fnPtr(&EnterCriticalSection)},
        {"ExitProcess", fnPtr(&ExitProcess)},
        {"ExpandEnvironmentStringsA", fnPtr(&ExpandEnvironmentStringsA)},
        {"FileTimeToLocalFileTime", fnPtr(&FileTimeToLocalFileTime)},
        {"FileTimeToSystemTime", fnPtr(&FileTimeToSystemTime)},
        {"FindClose", fnPtr(&FindClose)},
        {"FindFirstFileA", fnPtr(&FindFirstFileA)},
        {"FindFirstFileW", fnPtr(&FindFirstFileW)},
        {"FindFirstFileExW", fnPtr(&FindFirstFileExW)},
        {"FindNextFileA", fnPtr(&FindNextFileA)},
        {"FindNextFileW", fnPtr(&FindNextFileW)},
        {"FlsAlloc", fnPtr(&FlsAlloc)},
        {"FlsFree", fnPtr(&FlsFree)},
        {"FlsGetValue", fnPtr(&FlsGetValue)},
        {"FlsSetValue", fnPtr(&FlsSetValue)},
        {"FlushFileBuffers", fnPtr(&FlushFileBuffers)},
        {"FoldStringW", fnPtr(&FoldStringW)},
        {"FormatMessageA", fnPtr(&FormatMessageA)},
        {"FreeEnvironmentStringsA", fnPtr(&FreeEnvironmentStringsA)},
        {"FreeEnvironmentStringsW", fnPtr(&FreeEnvironmentStringsW)},
        {"FreeLibrary", fnPtr(&FreeLibrary)},
        {"DisableThreadLibraryCalls", fnPtr(&DisableThreadLibraryCalls)},
        {"GetACP", fnPtr(&GetACP)},
        {"GetCommandLineA", fnPtr(&GetCommandLineA)},
        {"GetCommandLineW", fnPtr(&GetCommandLineW)},
        {"InitializeSListHead", fnPtr(&InitializeSListHead)},
        {"InterlockedPushEntrySList", fnPtr(&InterlockedPushEntrySList)},
        {"InterlockedPopEntrySList", fnPtr(&InterlockedPopEntrySList)},
        {"InterlockedFlushSList", fnPtr(&InterlockedFlushSList)},
        {"QueryDepthSList", fnPtr(&QueryDepthSList)},
        {"GetConsoleCP", fnPtr(&GetConsoleCP)},
        {"GetConsoleMode", fnPtr(&GetConsoleMode)},
        {"GetConsoleOutputCP", fnPtr(&GetConsoleOutputCP)},
        {"GetCPInfo", fnPtr(&GetCPInfo)},
        {"GetCurrentDirectoryA", fnPtr(&GetCurrentDirectoryA)},
        {"GetTempPathA", fnPtr(&GetTempPathA)},
        {"GetCurrentDirectoryW", fnPtr(&GetCurrentDirectoryW)},
        {"SetCurrentDirectoryA", fnPtr(&SetCurrentDirectoryA)},
        {"SetCurrentDirectoryW", fnPtr(&SetCurrentDirectoryW)},
        {"GetCurrentProcess", fnPtr(&GetCurrentProcess)},
        {"GetCurrentProcessId", fnPtr(&GetCurrentProcessId)},
        {"GetCurrentThread", fnPtr(&GetCurrentThread)},
        {"GetCurrentThreadId", fnPtr(&GetCurrentThreadId)},
        {"GetDateFormatA", fnPtr(&GetDateFormatA)},
        {"GetDiskFreeSpaceExA", fnPtr(&GetDiskFreeSpaceExA)},
        {"GetDiskFreeSpaceW", fnPtr(&GetDiskFreeSpaceW)},
        {"GetDriveTypeA", fnPtr(&GetDriveTypeA)},
        {"GetVersion", fnPtr(&GetVersion)},
        {"GetVolumeInformationA", fnPtr(&GetVolumeInformationA)},
        {"GetVolumeInformationW", fnPtr(&GetVolumeInformationW)},
        {"GetEnvironmentStrings", fnPtr(&GetEnvironmentStringsA)},
        {"GetEnvironmentStringsA", fnPtr(&GetEnvironmentStringsA)},
        {"GetEnvironmentStringsW", fnPtr(&GetEnvironmentStringsW)},
        {"GetEnvironmentVariableA", fnPtr(&GetEnvironmentVariableA)},
        {"GetExitCodeThread", fnPtr(&GetExitCodeThread)},
        {"GetFileAttributesA", fnPtr(&GetFileAttributesA)},
        {"GetFileAttributesW", fnPtr(&GetFileAttributesW)},
        {"GetFileAttributesExW", fnPtr(&GetFileAttributesExW)},
        {"GetFileInformationByHandleEx", fnPtr(&GetFileInformationByHandleEx)},
        {"GetFinalPathNameByHandleW", fnPtr(&GetFinalPathNameByHandleW)},
        {"GetFileSize", fnPtr(&GetFileSize)},
        {"GetFileSizeEx", fnPtr(&GetFileSizeEx)},
        {"AreFileApisANSI", fnPtr(&AreFileApisANSI)},
        {"SetFileApisToANSI", fnPtr(&SetFileApisToANSI)},
        {"SetFileApisToOEM", fnPtr(&SetFileApisToOEM)},
        {"GetFileType", fnPtr(&GetFileType)},
        {"GetFileVersionInfoA", fnPtr(&GetFileVersionInfoA)},
        {"GetFileVersionInfoSizeA", fnPtr(&GetFileVersionInfoSizeA)},
        {"GetFullPathNameA", fnPtr(&GetFullPathNameA)},
        {"GetFullPathNameW", fnPtr(&GetFullPathNameW)},
        {"GetLastError", fnPtr(&GetLastError)},
        {"GetLocalTime", fnPtr(&GetLocalTime)},
        {"GetLocaleInfoA", fnPtr(&GetLocaleInfoA)},
        {"GetLogicalDrives", fnPtr(&GetLogicalDrives)},
        {"GetModuleFileNameA", fnPtr(&GetModuleFileNameA)},
        {"GetModuleFileNameW", fnPtr(&GetModuleFileNameW)},
        {"GetModuleHandleA", fnPtr(&GetModuleHandleA)},
        {"GetModuleHandleW", fnPtr(&GetModuleHandleW)},
        {"GetModuleHandleExA", fnPtr(&GetModuleHandleExA)},
        {"GetModuleHandleExW", fnPtr(&GetModuleHandleExW)},
        {"GetOEMCP", fnPtr(&GetOEMCP)},
        {"GetPrivateProfileIntA", fnPtr(&GetPrivateProfileIntA)},
        {"GetPrivateProfileIntW", fnPtr(&GetPrivateProfileIntW)},
        {"GetPrivateProfileStringA", fnPtr(&GetPrivateProfileStringA)},
        {"GetPrivateProfileStringW", fnPtr(&GetPrivateProfileStringW)},
        {"WritePrivateProfileStringA", fnPtr(&WritePrivateProfileStringA)},
        {"WritePrivateProfileStringW", fnPtr(&WritePrivateProfileStringW)},
        {"K32EnumProcessModules", fnPtr(&K32EnumProcessModules)},
        {"K32EnumProcesses", fnPtr(&K32EnumProcesses)},
        {"K32GetPerformanceInfo", fnPtr(&K32GetPerformanceInfo)},
        {"K32GetModuleFileNameExA", fnPtr(&K32GetModuleFileNameExA)},
        {"K32GetModuleFileNameExW", fnPtr(&K32GetModuleFileNameExW)},
        {"GetProcAddress", fnPtr(&GetProcAddress)},
        {"GetProcessAffinityMask", fnPtr(&GetProcessAffinityMask)},
        {"GetProcessHeap", fnPtr(&GetProcessHeap)},
        {"GetProcessId", fnPtr(&GetProcessId)},
        {"GetStartupInfoA", fnPtr(&GetStartupInfoA)},
        {"GetStartupInfoW", fnPtr(&GetStartupInfoW)},
        {"GetStdHandle", fnPtr(&GetStdHandle)},
        {"GetStringTypeA", fnPtr(&GetStringTypeA)},
        {"GetStringTypeW", fnPtr(&GetStringTypeW)},
        {"GetSystemDirectoryA", fnPtr(&GetSystemDirectoryA)},
        {"GetSystemInfo", fnPtr(&GetSystemInfo)},
        {"GetSystemTime", fnPtr(&GetSystemTime)},
        {"GetSystemTimeAsFileTime", fnPtr(&GetSystemTimeAsFileTime)},
        {"GetSystemTimes", fnPtr(&GetSystemTimes)},
        {"GetThreadPriority", fnPtr(&GetThreadPriority)},
        {"GetTickCount", fnPtr(&GetTickCount)},
        {"GetTimeFormatA", fnPtr(&GetTimeFormatA)},
        {"GetTimeZoneInformation", fnPtr(&GetTimeZoneInformation)},
        {"GetUserDefaultLangID", fnPtr(&GetUserDefaultLangID)},
        {"GetUserDefaultUILanguage", fnPtr(&GetUserDefaultUILanguage)},
        {"GetVersionExA", fnPtr(&GetVersionExA)},
        {"GetWindowsDirectoryA", fnPtr(&GetWindowsDirectoryA)},
        {"GlobalAlloc", fnPtr(&GlobalAlloc)},
        {"GlobalFlags", fnPtr(&GlobalFlags)},
        {"GlobalFree", fnPtr(&GlobalFree)},
        {"GlobalMemoryStatus", fnPtr(&GlobalMemoryStatus)},
        {"GlobalMemoryStatusEx", fnPtr(&GlobalMemoryStatusEx)},
        {"HeapAlloc", fnPtr(&HeapAlloc)},
        {"HeapCreate", fnPtr(&HeapCreate)},
        {"HeapDestroy", fnPtr(&HeapDestroy)},
        {"HeapFree", fnPtr(&HeapFree)},
        {"HeapReAlloc", fnPtr(&HeapReAlloc)},
        {"HeapSetInformation", fnPtr(&HeapSetInformation)},
        {"HeapSize", fnPtr(&HeapSize)},
        {"InitializeCriticalSection", fnPtr(&InitializeCriticalSection)},
        {"InitOnceBeginInitialize", fnPtr(&InitOnceBeginInitialize)},
        {"InitOnceComplete", fnPtr(&InitOnceComplete)},
        {"InitializeCriticalSectionAndSpinCount", fnPtr(&InitializeCriticalSectionAndSpinCount)},
        {"InitializeCriticalSectionEx", fnPtr(&InitializeCriticalSectionEx)},
        {"InitializeSRWLock", fnPtr(&InitializeSRWLock)},
        {"AcquireSRWLockExclusive", fnPtr(&AcquireSRWLockExclusive)},
        {"AcquireSRWLockShared", fnPtr(&AcquireSRWLockShared)},
        {"ReleaseSRWLockExclusive", fnPtr(&ReleaseSRWLockExclusive)},
        {"ReleaseSRWLockShared", fnPtr(&ReleaseSRWLockShared)},
        {"SleepConditionVariableSRW", fnPtr(&SleepConditionVariableSRW)},
        {"WakeConditionVariable", fnPtr(&WakeConditionVariable)},
        {"WakeAllConditionVariable", fnPtr(&WakeAllConditionVariable)},
        {"SleepEx", fnPtr(&SleepEx)},
        {"CreateEventExA", fnPtr(&CreateEventExA)},
        {"CreateEventExW", fnPtr(&CreateEventExW)},
        {"CreateSemaphoreExA", fnPtr(&CreateSemaphoreExA)},
        {"IsDebuggerPresent", fnPtr(&IsDebuggerPresent)},
        {"IsProcessorFeaturePresent", fnPtr(&IsProcessorFeaturePresent)},
        {"IsWow64Process", fnPtr(&IsWow64Process)},
        {"IsValidCodePage", fnPtr(&IsValidCodePage)},
        {"IsValidLocale", fnPtr(&IsValidLocale)},
        {"GetSystemDefaultLCID", fnPtr(&GetSystemDefaultLCID)},
        {"GetUserDefaultLCID", fnPtr(&GetUserDefaultLCID)},
        {"GetThreadLocale", fnPtr(&GetThreadLocale)},
        {"GetSystemDefaultLangID", fnPtr(&GetSystemDefaultLangID)},
        {"EnumSystemLocalesA", fnPtr(&EnumSystemLocalesA)},
        {"EnumSystemLocalesW", fnPtr(&EnumSystemLocalesW)},
        {"GetLocaleInfoW", fnPtr(&GetLocaleInfoW)},
        {"GetLocaleInfoEx", fnPtr(&GetLocaleInfoEx)},
        {"LCMapStringEx", fnPtr(&LCMapStringEx)},
        {"CompareStringA", fnPtr(&CompareStringA)},
        {"CompareStringW", fnPtr(&CompareStringW)},
        {"CompareStringEx", fnPtr(&CompareStringEx)},
        {"GetUserDefaultLocaleName", fnPtr(&GetUserDefaultLocaleName)},
        {"IsValidLocaleName", fnPtr(&IsValidLocaleName)},
        {"InterlockedCompareExchange", fnPtr(&InterlockedCompareExchange)},
        {"InterlockedDecrement", fnPtr(&InterlockedDecrement)},
        {"InterlockedExchange", fnPtr(&InterlockedExchange)},
        {"InterlockedExchangeAdd", fnPtr(&InterlockedExchangeAdd)},
        {"InterlockedIncrement", fnPtr(&InterlockedIncrement)},
        {"LCMapStringA", fnPtr(&LCMapStringA)},
        {"LCMapStringW", fnPtr(&LCMapStringW)},
        {"LeaveCriticalSection", fnPtr(&LeaveCriticalSection)},
        {"LoadLibraryA", fnPtr(&LoadLibraryA)},
        {"LoadLibraryExA", fnPtr(&LoadLibraryExA)},
        {"LoadLibraryExW", fnPtr(&LoadLibraryExW)},
        {"LoadLibraryW", fnPtr(&LoadLibraryW)},
        {"LocalAlloc", fnPtr(&LocalAlloc)},
        {"LocalFree", fnPtr(&LocalFree)},
        {"MapViewOfFile", fnPtr(&MapViewOfFile)},
        {"MoveFileA", fnPtr(&MoveFileA)},
        {"MultiByteToWideChar", fnPtr(&MultiByteToWideChar)},
        {"OpenEventA", fnPtr(&OpenEventA)},
        {"OpenFile", fnPtr(&OpenFile)},
        {"OpenFileMappingA", fnPtr(&OpenFileMappingA)},
        {"OpenFileMappingW", fnPtr(&OpenFileMappingW)},
        {"OpenProcess", fnPtr(&OpenProcess)},
        {"OpenThread", fnPtr(&OpenThread)},
        {"OutputDebugStringA", fnPtr(&OutputDebugStringA)},
        {"Process32First", fnPtr(&Process32First)},
        {"Process32Next", fnPtr(&Process32Next)},
        {"QueryPerformanceCounter", fnPtr(&QueryPerformanceCounter)},
        {"QueryPerformanceFrequency", fnPtr(&QueryPerformanceFrequency)},
        {"RaiseException", fnPtr(&RaiseException)},
        {"ReadConsoleW", fnPtr(&ReadConsoleW)},
        {"ReadFile", fnPtr(&ReadFile)},
        {"ReleaseMutex", fnPtr(&ReleaseMutex)},
        {"ReleaseSemaphore", fnPtr(&ReleaseSemaphore)},
        {"RemoveDirectoryA", fnPtr(&RemoveDirectoryA)},
        {"ResetEvent", fnPtr(&ResetEvent)},
        {"ResumeThread", fnPtr(&ResumeThread)},
        {"RtlUnwind", fnPtr(&RtlUnwind)},
        {"SetEndOfFile", fnPtr(&SetEndOfFile)},
        {"SetEnvironmentVariableA", fnPtr(&SetEnvironmentVariableA)},
        {"SetErrorMode", fnPtr(&SetErrorMode)},
        {"SetEvent", fnPtr(&SetEvent)},
        {"SetFileAttributesA", fnPtr(&SetFileAttributesA)},
        {"SetFilePointer", fnPtr(&SetFilePointer)},
        {"SetFilePointerEx", fnPtr(&SetFilePointerEx)},
        {"SetFileTime", fnPtr(&SetFileTime)},
        {"SetHandleCount", fnPtr(&SetHandleCount)},
        {"SetLastError", fnPtr(&SetLastError)},
        {"SetStdHandle", fnPtr(&SetStdHandle)},
        {"SetThreadAffinityMask", fnPtr(&SetThreadAffinityMask)},
        {"SetThreadPriority", fnPtr(&SetThreadPriority)},
        {"SetThreadPriorityBoost", fnPtr(&SetThreadPriorityBoost)},
        {"SetUnhandledExceptionFilter", fnPtr(&SetUnhandledExceptionFilter)},
        {"SetWaitableTimer", fnPtr(&SetWaitableTimer)},
        {"Sleep", fnPtr(&Sleep)},
        {"SuspendThread", fnPtr(&SuspendThread)},
        {"SystemTimeToFileTime", fnPtr(&SystemTimeToFileTime)},
        {"TerminateProcess", fnPtr(&TerminateProcess)},
        {"TerminateThread", fnPtr(&TerminateThread)},
        {"TlsAlloc", fnPtr(&TlsAlloc)},
        {"TlsFree", fnPtr(&TlsFree)},
        {"TlsGetValue", fnPtr(&TlsGetValue)},
        {"TlsSetValue", fnPtr(&TlsSetValue)},
        {"TryEnterCriticalSection", fnPtr(&TryEnterCriticalSection)},
        {"UnhandledExceptionFilter", fnPtr(&UnhandledExceptionFilter)},
        {"UnmapViewOfFile", fnPtr(&UnmapViewOfFile)},
        {"VerQueryValueA", fnPtr(&VerQueryValueA)},
        {"VirtualAlloc", fnPtr(&VirtualAlloc)},
        {"VirtualFree", fnPtr(&VirtualFree)},
        {"VirtualProtect", fnPtr(&VirtualProtect)},
        {"VirtualQuery", fnPtr(&VirtualQuery)},
        {"VirtualQueryEx", fnPtr(&VirtualQueryEx)},
        {"WaitForMultipleObjects", fnPtr(&WaitForMultipleObjects)},
        {"WaitForSingleObject", fnPtr(&WaitForSingleObject)},
        {"WaitForSingleObjectEx", fnPtr(&WaitForSingleObjectEx)},
        {"WideCharToMultiByte", fnPtr(&WideCharToMultiByte)},
        {"WriteConsoleA", fnPtr(&WriteConsoleA)},
        {"WriteConsoleW", fnPtr(&WriteConsoleW)},
        {"WriteFile", fnPtr(&WriteFile)},
        {"lstrcmpiA", fnPtr(&lstrcmpiA)},
        {"lstrcmpA", fnPtr(&lstrcmpA)},
        {"lstrcpyA", fnPtr(&lstrcpyA)},
        {"lstrcatA", fnPtr(&lstrcatA)},
        {"lstrlenA", fnPtr(&lstrlenA)},
        {"lstrlenW", fnPtr(&lstrlenW)},
        {"CompareFileTime", fnPtr(&CompareFileTime)},
        {"GetFileTime", fnPtr(&GetFileTime)},
        {"QueueUserAPC", fnPtr(&QueueUserAPC)},
    };
    return table;
}

void* resolveKernel32(const ImportFunction& fn) {
    if (!fn.name) {
        return nullptr;
    }
    // FT_Thunk is a Win9x-only 16-bit thunk export that Windows NT does not
    // provide.
    if (*fn.name == "FT_Thunk") {
        return nullptr;
    }
    const auto& table = kernel32Table();
    const auto it = table.find(*fn.name);
    return it == table.end() ? nullptr : it->second;
}

void* resolveWinmm(const ImportFunction& fn) {
    if (!fn.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"timeGetTime", fnPtr(&timeGetTime)},
        {"timeBeginPeriod", fnPtr(&timeBeginPeriod)},
        {"timeEndPeriod", fnPtr(&timeEndPeriod)},
    };
    const auto it = table.find(*fn.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace

#ifdef LINVX_FREEZE_DIAGNOSTICS
int snapshotHeldCriticalSections(HeldCritSection* out, int maxCount) {
    return snapshotHeldCriticalSectionsImpl(out, maxCount);
}

int snapshotCritSecDebug(CritSecDebugInfo* out, int maxCount) {
    return snapshotCritSecDebugImpl(out, maxCount);
}

int snapshotCritEvents(CritEventInfo* out, int maxCount) {
    return snapshotCritEventsImpl(out, maxCount);
}

void getCriticalSectionRegistryStats(int* trackedCount, int* overflowCount) {
    if (trackedCount != nullptr) {
        *trackedCount = g_trackedCritCount.load(std::memory_order_relaxed);
    }
    if (overflowCount != nullptr) {
        *overflowCount = g_trackedCritOverflow.load(std::memory_order_relaxed);
    }
}
#endif

// Handles the helper window messages used by the in-process SMS channel.
// The title sends SendMessageA to the HWND advertised in the SMS mapping;
// commands are executed against this process's memory.
std::int32_t dispatchSmsLauncherMessage(std::uint32_t message, std::uint32_t wParam,
                                        std::uint32_t lParam) {
    const auto readDword = [](const std::uint8_t* base, std::size_t offset) -> std::uint32_t {
        std::uint32_t value = 0;
        std::memcpy(&value, base + offset, sizeof(value));
        return value;
    };
    if (message == 0xab52u) {
        if (lParam < 0x10000u) {
            return 0;
        }
        const auto* block = reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(lParam));
        const std::uint32_t command = readDword(block, 0x10);
        const std::uint32_t address = readDword(block, 0x14);
        const std::uint32_t address2 = readDword(block, 0x18);
        if (command == 0x33u) {
            const std::int32_t result = static_cast<std::int32_t>(address + address2);
            if (traceApiEnabled()) {
                std::fprintf(stderr, "linvx: SMS cmd 0x33 -> 0x%08x\n", result);
            }
            return result;
        }
        if (command == 0x12u) {
            static constexpr std::uint32_t kSmsTable[16] = {
                8, 0xb, 0xf1, 1, 0xf0, 2, 7, 0xc, 3, 0xf3, 9, 6, 0xa, 5, 4, 0xf2,
            };
            if (address2 >= 0x10000u) {
                std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(address2)),
                            kSmsTable, sizeof(kSmsTable));
                if (traceApiEnabled()) {
                    std::fprintf(stderr, "linvx: SMS cmd 0x12 -> wrote table to 0x%08x\n", address2);
                }
            }
            return 0;
        }
        if (command == 0x64u) {
            if (address >= 0x10000u) {
                const std::uint32_t one = 1;
                std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(address)), &one,
                            sizeof(one));
                if (traceApiEnabled()) {
                    std::fprintf(stderr, "linvx: SMS cmd 0x64 -> wrote 1 to 0x%08x\n", address);
                }
            }
            return 0;
        }
        return 0;
    }
    if (message == 0xab5du) {
        if (wParam == 1) {
            if (traceApiEnabled()) {
                std::fprintf(stderr, "linvx: SMS msg 0xab5d(1) -> event acknowledged\n");
            }
            return 0x64;
        }
        if (wParam == 2) {
            static const char16_t kAppName[] = u"GTAIV.exe";
            return static_cast<std::int32_t>(
                reinterpret_cast<std::uintptr_t>(&kAppName[0]));
        }
        return 0;
    }
    // Other SMS messages return 1 from the helper window procedure.
    return 1;
}

std::string hostPathForWindows(std::string_view path) { return winPathToLinux(path); }

void* trackTitleAlloc(void* ptr) { return trackAlloc(ptr); }
bool releaseTitleAlloc(void* ptr) { return releaseTracked(ptr); }

void init(Context context) { g_ctx = std::move(context); }

Context* contextPtr() { return &g_ctx; }

void* processHeapHandle() { return &g_processHeap; }

std::string modulePathForHandle(void* handle) { return modulePathFor(handle); }

std::vector<void*> loadedModuleBases() {
    std::vector<void*> out;
    if (g_ctx.loader != nullptr) {
        for (const auto& image : g_ctx.loader->images()) {
            out.push_back(image->base);
        }
    }
    return out;
}

namespace {

constexpr std::size_t kSyntheticImageSize = 0x100000;
constexpr std::size_t kSyntheticHeadersSize = 0x400;

template <typename T>
void writeLe(std::uint8_t* p, std::size_t off, T value) {
    std::memcpy(p + off, &value, sizeof(T));
}

extern "C" std::int32_t __attribute__((stdcall)) SHGetFolderPathA(void*, int, void*, std::uint32_t,
                                                                 char*);
extern "C" std::int32_t __attribute__((stdcall)) SHGetFolderPathW(void*, int, void*, std::uint32_t,
                                                                 std::uint16_t*);

std::vector<std::pair<std::string, void*>> nativeExportsFor(std::string_view module) {
    std::vector<std::pair<std::string, void*>> out;
    if (module == "kernel32.dll") {
        for (const auto& [name, fn] : kernel32Table()) {
            if (name == "FT_Thunk") {
                continue;
            }
            out.emplace_back(name, fn);
        }
    } else if (module == "shfolder.dll") {
        out.emplace_back("SHGetFolderPathA", reinterpret_cast<void*>(&SHGetFolderPathA));
        out.emplace_back("SHGetFolderPathW", reinterpret_cast<void*>(&SHGetFolderPathW));
    } else if (module == "ntdll.dll") {
        out.emplace_back("NtQueryPerformanceCounter",
                         reinterpret_cast<void*>(&NtQueryPerformanceCounter));
        out.emplace_back("mbstowcs", reinterpret_cast<void*>(&linvx_mbstowcs));
    }
    std::sort(out.begin(), out.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return out;
}

// Builds a minimal but structurally valid in-memory PE32 DLL image exposing
// our native implementations through its export directory. Callers that find
// kernel32 through PEB->Ldr parse its PE export table directly instead of
// calling GetProcAddress / the IAT.
void* createSyntheticModuleImage(std::string_view moduleKey) {
    std::vector<std::pair<std::string, void*>> exports = nativeExportsFor(moduleKey);
    const std::size_t codeRva = 0x1000;
    const std::size_t codeSize =
        std::max<std::size_t>(0x1000, exports.size() * 16);
    const std::size_t codeSizeAligned = (codeSize + 0xfff) & ~std::size_t{0xfff};
    const std::size_t rdataRva = codeRva + codeSizeAligned;

    // Sub-allocation layout inside .rdata for the export directory.
    std::size_t off = 0;
    const std::size_t exportDirOff = off;
    off += 40;
    const std::size_t functionsOff = off;
    off += exports.size() * 4;
    const std::size_t namesOff = off;
    off += exports.size() * 4;
    off += (4 - (off & 3)) & 3;
    const std::size_t ordinalsOff = off;
    off += exports.size() * 2;
    const std::size_t dllNameOff = off;
    off += moduleKey.size() + 1;
    std::vector<std::size_t> nameOffsets;
    nameOffsets.reserve(exports.size());
    for (const auto& [name, fn] : exports) {
        nameOffsets.push_back(off);
        off += name.size() + 1;
    }
    const std::size_t exportSize = off;
    const std::size_t rdataSizeAligned = (exportSize + 0xfff) & ~std::size_t{0xfff};
    if (kSyntheticHeadersSize + codeSizeAligned + rdataSizeAligned > kSyntheticImageSize) {
        return nullptr;
    }

    const std::uintptr_t preferred =
        0x70000000u + static_cast<std::uintptr_t>(g_pseudoNext++) * 0x200000u;
    void* mapped = ::mmap(reinterpret_cast<void*>(preferred), kSyntheticImageSize,
                          PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mapped == MAP_FAILED) {
        mapped = ::mmap(nullptr, kSyntheticImageSize, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    if (mapped == MAP_FAILED) {
        return nullptr;
    }
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(mapped);
    auto* bytes = static_cast<std::uint8_t*>(mapped);
    std::memset(bytes, 0, kSyntheticImageSize);

    // DOS header + PE signature + COFF header + PE32 optional header.
    writeLe<std::uint16_t>(bytes, 0x00, 0x5A4D); // e_magic "MZ"
    writeLe<std::uint16_t>(bytes, 0x02, 0x90);
    writeLe<std::uint16_t>(bytes, 0x04, 3);
    writeLe<std::uint16_t>(bytes, 0x08, 4);
    writeLe<std::uint16_t>(bytes, 0x0C, 0xFFFF);
    writeLe<std::uint16_t>(bytes, 0x10, 0xB8);
    writeLe<std::uint16_t>(bytes, 0x18, 0x40);
    writeLe<std::uint32_t>(bytes, 0x3C, 0x80); // e_lfanew
    const std::size_t nt = 0x80;
    std::memcpy(bytes + nt, "PE\0\0", 4);
    const std::size_t coff = nt + 4;
    writeLe<std::uint16_t>(bytes, coff + 0, 0x014C); // i386
    writeLe<std::uint16_t>(bytes, coff + 2, 2);      // NumberOfSections
    writeLe<std::uint32_t>(bytes, coff + 4, 0);
    writeLe<std::uint32_t>(bytes, coff + 8, 0);
    writeLe<std::uint32_t>(bytes, coff + 12, 0);
    writeLe<std::uint16_t>(bytes, coff + 16, 0xE0); // SizeOfOptionalHeader
    writeLe<std::uint16_t>(bytes, coff + 18, 0x2102); // EXECUTABLE_IMAGE|32BIT|DLL
    const std::size_t opt = coff + 20;
    writeLe<std::uint16_t>(bytes, opt + 0x00, 0x10B); // PE32 magic
    writeLe<std::uint8_t>(bytes, opt + 0x02, 9);
    writeLe<std::uint8_t>(bytes, opt + 0x03, 0);
    writeLe<std::uint32_t>(bytes, opt + 0x04, static_cast<std::uint32_t>(codeSizeAligned));
    writeLe<std::uint32_t>(bytes, opt + 0x08, static_cast<std::uint32_t>(rdataSizeAligned));
    writeLe<std::uint32_t>(bytes, opt + 0x0C, 0);
    writeLe<std::uint32_t>(bytes, opt + 0x10, 0); // AddressOfEntryPoint
    writeLe<std::uint32_t>(bytes, opt + 0x14, static_cast<std::uint32_t>(codeRva));
    writeLe<std::uint32_t>(bytes, opt + 0x18, static_cast<std::uint32_t>(rdataRva));
    writeLe<std::uint32_t>(bytes, opt + 0x1C, static_cast<std::uint32_t>(base));
    writeLe<std::uint32_t>(bytes, opt + 0x20, 0x1000); // SectionAlignment
    writeLe<std::uint32_t>(bytes, opt + 0x24, 0x200);  // FileAlignment
    writeLe<std::uint16_t>(bytes, opt + 0x28, 6);
    writeLe<std::uint16_t>(bytes, opt + 0x2A, 1);
    writeLe<std::uint16_t>(bytes, opt + 0x2C, 0);
    writeLe<std::uint16_t>(bytes, opt + 0x2E, 0);
    writeLe<std::uint16_t>(bytes, opt + 0x30, 6);
    writeLe<std::uint16_t>(bytes, opt + 0x32, 1);
    writeLe<std::uint32_t>(bytes, opt + 0x34, 0);
    writeLe<std::uint32_t>(bytes, opt + 0x38, static_cast<std::uint32_t>(kSyntheticImageSize));
    writeLe<std::uint32_t>(bytes, opt + 0x3C, static_cast<std::uint32_t>(kSyntheticHeadersSize));
    writeLe<std::uint32_t>(bytes, opt + 0x40, 0);
    writeLe<std::uint16_t>(bytes, opt + 0x44, 2); // GUI subsystem
    writeLe<std::uint16_t>(bytes, opt + 0x46, 0);
    writeLe<std::uint32_t>(bytes, opt + 0x48, 0x100000);
    writeLe<std::uint32_t>(bytes, opt + 0x4C, 0x1000);
    writeLe<std::uint32_t>(bytes, opt + 0x50, 0x100000);
    writeLe<std::uint32_t>(bytes, opt + 0x54, 0x1000);
    writeLe<std::uint32_t>(bytes, opt + 0x58, 0);
    writeLe<std::uint32_t>(bytes, opt + 0x5C, 16); // NumberOfRvaAndSizes
    writeLe<std::uint32_t>(bytes, opt + 0x60, static_cast<std::uint32_t>(rdataRva));
    writeLe<std::uint32_t>(bytes, opt + 0x64, static_cast<std::uint32_t>(exportSize));

    // Section headers.
    const auto writeSection = [&](std::size_t index, const char* name, std::uint32_t rva,
                                  std::uint32_t size, std::uint32_t chars) {
        std::uint8_t* sh = bytes + coff + 20 + 0xE0 + index * 40;
        std::memset(sh, 0, 40);
        std::memcpy(sh, name, std::min<std::size_t>(std::strlen(name), 8));
        writeLe<std::uint32_t>(sh, 8, size);
        writeLe<std::uint32_t>(sh, 12, rva);
        writeLe<std::uint32_t>(sh, 16, size);
        writeLe<std::uint32_t>(sh, 20, rva);
        writeLe<std::uint32_t>(sh, 36, chars);
    };
    writeSection(0, ".text", static_cast<std::uint32_t>(codeRva),
                 static_cast<std::uint32_t>(codeSizeAligned), 0x60000020);
    writeSection(1, ".rdata", static_cast<std::uint32_t>(rdataRva),
                 static_cast<std::uint32_t>(rdataSizeAligned), 0x40000040);

    // Export directory + tables + names.
    auto* rdata = bytes + rdataRva;
    writeLe<std::uint32_t>(rdata, exportDirOff + 0x00, 0);
    writeLe<std::uint32_t>(rdata, exportDirOff + 0x04, 0);
    writeLe<std::uint16_t>(rdata, exportDirOff + 0x08, 0);
    writeLe<std::uint16_t>(rdata, exportDirOff + 0x0A, 0);
    writeLe<std::uint32_t>(rdata, exportDirOff + 0x0C,
                           static_cast<std::uint32_t>(rdataRva + dllNameOff));
    writeLe<std::uint32_t>(rdata, exportDirOff + 0x10, 1); // Ordinal Base
    writeLe<std::uint32_t>(rdata, exportDirOff + 0x14,
                           static_cast<std::uint32_t>(exports.size()));
    writeLe<std::uint32_t>(rdata, exportDirOff + 0x18,
                           static_cast<std::uint32_t>(exports.size()));
    writeLe<std::uint32_t>(rdata, exportDirOff + 0x1C,
                           static_cast<std::uint32_t>(rdataRva + functionsOff));
    writeLe<std::uint32_t>(rdata, exportDirOff + 0x20,
                           static_cast<std::uint32_t>(rdataRva + namesOff));
    writeLe<std::uint32_t>(rdata, exportDirOff + 0x24,
                           static_cast<std::uint32_t>(rdataRva + ordinalsOff));
    std::memcpy(rdata + dllNameOff, moduleKey.data(), moduleKey.size());
    rdata[dllNameOff + moduleKey.size()] = 0;
    for (std::size_t i = 0; i < exports.size(); ++i) {
        const auto& [name, fn] = exports[i];
        const std::size_t stubRva = codeRva + i * 16;
        std::uint8_t* stub = bytes + stubRva;
        void* target = g_ctx.wrapNative ? makeNativeTrampoline(fn) : fn;
        const std::uint64_t from = base + stubRva + 5;
        const std::uint32_t rel =
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(target) - from);
        stub[0] = 0xE9; // jmp rel32
        writeLe<std::uint32_t>(stub, 1, rel);
        stub[5] = 0xCC;
        writeLe<std::uint32_t>(rdata, functionsOff + i * 4,
                               static_cast<std::uint32_t>(stubRva));
        writeLe<std::uint32_t>(rdata, namesOff + i * 4,
                               static_cast<std::uint32_t>(rdataRva + nameOffsets[i]));
        writeLe<std::uint16_t>(rdata, ordinalsOff + i * 2, static_cast<std::uint16_t>(i));
        std::memcpy(rdata + nameOffsets[i], name.data(), name.size());
        rdata[nameOffsets[i] + name.size()] = 0;
    }
    ::mprotect(mapped, kSyntheticImageSize, PROT_READ | PROT_EXEC);
    return mapped;
}

} // namespace

void* moduleHandleFor(std::string_view name) {
    const std::string key = name.empty() ? std::string{} : basenameLower(name);
    if (key.empty()) {
        if (g_ctx.loader != nullptr && !g_ctx.loader->images().empty()) {
            return g_ctx.loader->images().front()->base;
        }
        return nullptr;
    }
    if (g_ctx.loader != nullptr) {
        for (const auto& image : g_ctx.loader->images()) {
            if (lower(image->path.filename().string()) == key) {
                return image->base;
            }
        }
    }
    std::lock_guard lock(g_mu);
    if (auto it = g_pseudoByName.find(key); it != g_pseudoByName.end()) {
        return reinterpret_cast<void*>(it->second);
    }
    void* image = createSyntheticModuleImage(key);
    if (image == nullptr) {
        return nullptr;
    }
    const auto handle = reinterpret_cast<std::uintptr_t>(image);
    g_pseudoByName.emplace(key, handle);
    g_nameByPseudo.emplace(handle, key);
    return image;
}

std::string dllNameForModule(void* handle) {
    if (handle == nullptr) {
        return {};
    }
    if (g_ctx.loader != nullptr) {
        for (const auto& image : g_ctx.loader->images()) {
            if (image->base == handle) {
                return lower(image->path.filename().string());
            }
        }
    }
    std::lock_guard lock(g_mu);
    if (auto it = g_nameByPseudo.find(reinterpret_cast<std::uintptr_t>(handle)); it != g_nameByPseudo.end()) {
        return it->second;
    }
    return {};
}


// --- XInput (xinput9_1_0.dll / xinput1_*.dll) ------------------------------------
// SDL game controllers are exposed through XInput slots 0..3 when connected.

constexpr DWORD kXInputDeviceNotConnected = 0x48Fu;
constexpr DWORD kXInputErrorEmpty = 430u;
constexpr std::uint16_t kXInputGamepadDpadUp = 0x0001;
constexpr std::uint16_t kXInputGamepadDpadDown = 0x0002;
constexpr std::uint16_t kXInputGamepadDpadLeft = 0x0004;
constexpr std::uint16_t kXInputGamepadDpadRight = 0x0008;
constexpr std::uint16_t kXInputGamepadStart = 0x0010;
constexpr std::uint16_t kXInputGamepadBack = 0x0020;
constexpr std::uint16_t kXInputGamepadLeftThumb = 0x0040;
constexpr std::uint16_t kXInputGamepadRightThumb = 0x0080;
constexpr std::uint16_t kXInputGamepadLeftShoulder = 0x0100;
constexpr std::uint16_t kXInputGamepadRightShoulder = 0x0200;
constexpr std::uint16_t kXInputGamepadGuide = 0x0400;
constexpr std::uint16_t kXInputGamepadA = 0x1000;
constexpr std::uint16_t kXInputGamepadB = 0x2000;
constexpr std::uint16_t kXInputGamepadX = 0x4000;
constexpr std::uint16_t kXInputGamepadY = 0x8000;

struct XInputGamepad {
    std::uint16_t buttons = 0;
    std::uint8_t leftTrigger = 0;
    std::uint8_t rightTrigger = 0;
    std::int16_t thumbLX = 0;
    std::int16_t thumbLY = 0;
    std::int16_t thumbRX = 0;
    std::int16_t thumbRY = 0;
};
static_assert(sizeof(XInputGamepad) == 12);

struct XInputState {
    DWORD packetNumber = 0;
    XInputGamepad gamepad{};
};
static_assert(sizeof(XInputState) == 16);

struct XInputVibration {
    std::uint16_t leftMotorSpeed = 0;
    std::uint16_t rightMotorSpeed = 0;
};
static_assert(sizeof(XInputVibration) == 4);

struct XInputCapabilities {
    std::uint8_t type = 0;
    std::uint8_t subType = 0;
    std::uint16_t flags = 0;
    XInputGamepad gamepad{};
    XInputVibration vibration{};
};
static_assert(sizeof(XInputCapabilities) == 20);

struct XInputBatteryInformation {
    std::uint8_t batteryType = 0;
    std::uint8_t batteryLevel = 0;
};
static_assert(sizeof(XInputBatteryInformation) == 2);

std::mutex g_xinputMu;
XInputGamepad g_xinputLast[4]{};
DWORD g_xinputPacket[4]{};
std::atomic<bool> g_xinputEnabled{true};

std::uint8_t xinputTriggerValue(std::int32_t raw) {
    const std::int64_t clamped = std::clamp<std::int64_t>(raw, 0, 32767);
    return static_cast<std::uint8_t>((clamped * 255 + 16383) / 32767);
}

std::int16_t xinputThumbY(std::int32_t raw) {
    const int inverted = -std::clamp(raw, -32768, 32767);
    return static_cast<std::int16_t>(std::clamp(inverted, -32768, 32767));
}

XInputGamepad makeXInputGamepad(const HostControllerState& state) {
    XInputGamepad pad{};
    const std::uint32_t buttons = state.buttons;
    if (buttons & hostControllerButtonBit(kHostButtonA)) pad.buttons |= kXInputGamepadA;
    if (buttons & hostControllerButtonBit(kHostButtonB)) pad.buttons |= kXInputGamepadB;
    if (buttons & hostControllerButtonBit(kHostButtonX)) pad.buttons |= kXInputGamepadX;
    if (buttons & hostControllerButtonBit(kHostButtonY)) pad.buttons |= kXInputGamepadY;
    if (buttons & hostControllerButtonBit(kHostButtonBack)) pad.buttons |= kXInputGamepadBack;
    if (buttons & hostControllerButtonBit(kHostButtonGuide)) pad.buttons |= kXInputGamepadGuide;
    if (buttons & hostControllerButtonBit(kHostButtonStart)) pad.buttons |= kXInputGamepadStart;
    if (buttons & hostControllerButtonBit(kHostButtonLeftStick)) pad.buttons |= kXInputGamepadLeftThumb;
    if (buttons & hostControllerButtonBit(kHostButtonRightStick)) pad.buttons |= kXInputGamepadRightThumb;
    if (buttons & hostControllerButtonBit(kHostButtonLeftShoulder)) pad.buttons |= kXInputGamepadLeftShoulder;
    if (buttons & hostControllerButtonBit(kHostButtonRightShoulder)) pad.buttons |= kXInputGamepadRightShoulder;
    if (buttons & hostControllerButtonBit(kHostButtonDpadUp)) pad.buttons |= kXInputGamepadDpadUp;
    if (buttons & hostControllerButtonBit(kHostButtonDpadDown)) pad.buttons |= kXInputGamepadDpadDown;
    if (buttons & hostControllerButtonBit(kHostButtonDpadLeft)) pad.buttons |= kXInputGamepadDpadLeft;
    if (buttons & hostControllerButtonBit(kHostButtonDpadRight)) pad.buttons |= kXInputGamepadDpadRight;
    pad.leftTrigger = xinputTriggerValue(state.axes[kHostAxisLeftTrigger]);
    pad.rightTrigger = xinputTriggerValue(state.axes[kHostAxisRightTrigger]);
    pad.thumbLX = static_cast<std::int16_t>(std::clamp(state.axes[kHostAxisLeftX], -32768, 32767));
    pad.thumbLY = xinputThumbY(state.axes[kHostAxisLeftY]);
    pad.thumbRX = static_cast<std::int16_t>(std::clamp(state.axes[kHostAxisRightX], -32768, 32767));
    pad.thumbRY = xinputThumbY(state.axes[kHostAxisRightY]);
    return pad;
}

extern "C" DWORD WINAPI XInputGetState(DWORD userIndex, void* rawState) {
    if (userIndex >= 4) return kXInputDeviceNotConnected;
    if (rawState == nullptr) return kErrorInvalidParameter;
    pumpSdlInput();
    HostControllerInfo info;
    HostControllerState state;
    if (!hostControllerReadBySlot(userIndex, &info, &state)) {
        return kXInputDeviceNotConnected;
    }
    XInputGamepad pad{};
    if (g_xinputEnabled.load()) {
        pad = makeXInputGamepad(state);
    }
    auto* target = static_cast<XInputState*>(rawState);
    std::lock_guard lock(g_xinputMu);
    if (std::memcmp(&pad, &g_xinputLast[userIndex], sizeof(pad)) != 0) {
        g_xinputLast[userIndex] = pad;
        ++g_xinputPacket[userIndex];
    }
    target->packetNumber = g_xinputPacket[userIndex];
    target->gamepad = pad;
    return kErrorSuccess;
}
extern "C" DWORD WINAPI XInputSetState(DWORD userIndex, void* rawVibration) {
    if (userIndex >= 4) return kXInputDeviceNotConnected;
    if (rawVibration == nullptr) return kErrorInvalidParameter;
    pumpSdlInput();
    if (!hostControllerReadBySlot(userIndex, nullptr, nullptr)) {
        return kXInputDeviceNotConnected;
    }
    const auto* vibration = static_cast<const XInputVibration*>(rawVibration);
    (void)hostControllerSetRumble(userIndex, vibration->leftMotorSpeed,
                                  vibration->rightMotorSpeed, 500);
    return kErrorSuccess;
}
extern "C" DWORD WINAPI XInputGetCapabilities(DWORD userIndex, DWORD, void* rawCaps) {
    if (userIndex >= 4) return kXInputDeviceNotConnected;
    if (rawCaps == nullptr) return kErrorInvalidParameter;
    pumpSdlInput();
    if (!hostControllerReadBySlot(userIndex, nullptr, nullptr)) {
        return kXInputDeviceNotConnected;
    }
    auto* caps = static_cast<XInputCapabilities*>(rawCaps);
    *caps = XInputCapabilities{};
    caps->type = 1;    // XINPUT_DEVTYPE_GAMEPAD
    caps->subType = 1; // XINPUT_DEVSUBTYPE_GAMEPAD
    caps->flags = 0;
    caps->gamepad.buttons = 0xF7FFu;
    caps->gamepad.leftTrigger = 0xFFu;
    caps->gamepad.rightTrigger = 0xFFu;
    return kErrorSuccess;
}
extern "C" void WINAPI XInputEnable(BOOL enable) {
    g_xinputEnabled.store(enable != 0);
}
extern "C" DWORD WINAPI XInputGetBatteryInformation(DWORD userIndex, std::uint8_t,
                                                     void* rawInfo) {
    if (userIndex >= 4) return kXInputDeviceNotConnected;
    if (rawInfo == nullptr) return kErrorInvalidParameter;
    pumpSdlInput();
    if (!hostControllerReadBySlot(userIndex, nullptr, nullptr)) {
        return kXInputDeviceNotConnected;
    }
    auto* info = static_cast<XInputBatteryInformation*>(rawInfo);
    info->batteryType = 1;  // XINPUT_BATTERY_TYPE_WIRED
    info->batteryLevel = 3; // XINPUT_BATTERY_LEVEL_FULL
    return kErrorSuccess;
}
extern "C" DWORD WINAPI XInputGetKeystroke(DWORD userIndex, DWORD, void*) {
    if (userIndex < 4) {
        pumpSdlInput();
        if (!hostControllerReadBySlot(userIndex, nullptr, nullptr)) {
            return kXInputDeviceNotConnected;
        }
    }
    return kXInputErrorEmpty;
}
extern "C" DWORD WINAPI XInputGetDSoundAudioDeviceGuids(DWORD userIndex, void* renderGuid,
                                                         void* captureGuid) {
    if (userIndex >= 4) return kXInputDeviceNotConnected;
    pumpSdlInput();
    if (!hostControllerReadBySlot(userIndex, nullptr, nullptr)) {
        return kXInputDeviceNotConnected;
    }
    if (renderGuid != nullptr) std::memset(renderGuid, 0, 16);
    if (captureGuid != nullptr) std::memset(captureGuid, 0, 16);
    return kErrorSuccess;
}
extern "C" DWORD WINAPI XInputGetAudioDeviceIds(DWORD userIndex, void*, void*, void*, void*) {
    if (userIndex >= 4) return kXInputDeviceNotConnected;
    pumpSdlInput();
    if (!hostControllerReadBySlot(userIndex, nullptr, nullptr)) {
        return kXInputDeviceNotConnected;
    }
    return kErrorSuccess;
}


// --- WinINet (offline mode) -----------------------------------------------------
// GTA IV checks connectivity at startup/after the intro; report no internet and
// fail HTTP operations cleanly so single-player startup continues offline.

using HINTERNET = void*;
HINTERNET kDummyInternet() { return reinterpret_cast<HINTERNET>(static_cast<std::uintptr_t>(0x1)); }

extern "C" BOOL WINAPI InternetGetConnectedState(DWORD* flags, DWORD) {
    if (flags != nullptr) *flags = 0;
    return kFalse;
}
extern "C" BOOL WINAPI InternetCheckConnectionA(const char*, DWORD, DWORD) { return kFalse; }
extern "C" HINTERNET WINAPI InternetOpenA(const char*, DWORD, const char*, const char*, DWORD) {
    return kDummyInternet();
}
extern "C" HINTERNET WINAPI InternetConnectA(HINTERNET, const char*, std::uint16_t, const char*,
                                             const char*, DWORD, DWORD, std::uintptr_t) {
    return nullptr;
}
extern "C" HINTERNET WINAPI HttpOpenRequestA(HINTERNET, const char*, const char*, const char*,
                                             const char*, const char* const*, DWORD,
                                             std::uintptr_t) {
    return nullptr;
}
extern "C" BOOL WINAPI HttpSendRequestA(HINTERNET, const char*, DWORD, const void*, DWORD) {
    return kFalse;
}
extern "C" BOOL WINAPI HttpSendRequestExA(HINTERNET, void*, void*, DWORD, std::uintptr_t) {
    return kFalse;
}
extern "C" BOOL WINAPI HttpEndRequestA(HINTERNET, void*, DWORD, std::uintptr_t) {
    return kFalse;
}
extern "C" BOOL WINAPI HttpAddRequestHeadersA(HINTERNET, const char*, DWORD, DWORD) {
    return kFalse;
}
extern "C" BOOL WINAPI InternetCrackUrlA(const char*, DWORD, DWORD, void*) { return kFalse; }
extern "C" BOOL WINAPI InternetWriteFile(HINTERNET, const void*, DWORD, DWORD* written) {
    if (written != nullptr) *written = 0;
    return kFalse;
}
extern "C" BOOL WINAPI InternetReadFile(HINTERNET, void*, DWORD, DWORD* read) {
    if (read != nullptr) *read = 0;
    return kFalse;
}
extern "C" BOOL WINAPI InternetQueryDataAvailable(HINTERNET, DWORD* available, DWORD,
                                                   std::uintptr_t) {
    if (available != nullptr) *available = 0;
    return kFalse;
}
extern "C" BOOL WINAPI InternetCloseHandle(HINTERNET) { return kTrue; }

// --- minimal WS2_32 / Winsock surface ------------------------------------------------
// Networking is not implemented; these exist so titles that merely initialize
// Winsock (or touch it through ordinals) do not hit missing-import stubs.

extern "C" int WINAPI WSAStartup(std::uint32_t version, void* data) {
    if (data != nullptr) {
        std::memset(data, 0, 400);
        *static_cast<std::uint16_t*>(data) = static_cast<std::uint16_t>(version);
    }
    return 0;
}
extern "C" int WINAPI WSAGetLastError() { return 0; }
extern "C" void WINAPI WSASetLastError(int) {}
extern "C" int WINAPI WSASetEvent(HANDLE) { return 0; }
extern "C" std::uint32_t WINAPI ws2_socket(int, int, int) { return static_cast<std::uint32_t>(-1); }
extern "C" int WINAPI ws2_closesocket(std::uint32_t) { return -1; }
extern "C" int WINAPI ws2_bind(std::uint32_t, const void*, int) { return -1; }
extern "C" int WINAPI ws2_listen(std::uint32_t, int) { return -1; }
extern "C" std::uint32_t WINAPI ws2_accept(std::uint32_t, void*, int*) { return static_cast<std::uint32_t>(-1); }
extern "C" int WINAPI ws2_connect(std::uint32_t, const void*, int) { return -1; }
extern "C" int WINAPI ws2_getpeername(std::uint32_t, void*, int*) { return -1; }
extern "C" int WINAPI ws2_getsockname(std::uint32_t, void*, int*) { return -1; }
extern "C" int WINAPI ws2_getsockopt(std::uint32_t, int, int, void*, int*) { return -1; }
extern "C" int WINAPI ws2_setsockopt(std::uint32_t, int, int, const void*, int) { return -1; }
extern "C" int WINAPI ws2_ioctlsocket(std::uint32_t, long, std::uint32_t*) { return -1; }
extern "C" int WINAPI ws2_shutdown(std::uint32_t, int) { return -1; }
extern "C" int WINAPI ws2_recv(std::uint32_t, char*, int, int) { return -1; }
extern "C" int WINAPI ws2_recvfrom(std::uint32_t, char*, int, int, void*, int*) { return -1; }
extern "C" int WINAPI ws2_send(std::uint32_t, const char*, int, int) { return -1; }
extern "C" int WINAPI ws2_sendto(std::uint32_t, const char*, int, int, const void*, int) { return -1; }
extern "C" int WINAPI WSASendTo(std::uint32_t, void*, std::uint32_t, std::uint32_t, std::uint32_t, const void*, int, void*, void*) { return -1; }
extern "C" int WINAPI ws2_select(int, void*, void*, void*, const void*) { return 0; }
extern "C" std::uint32_t WINAPI ws2_inet_addr(const char*) { return 0xffffffffu; }
extern "C" std::uint32_t WINAPI ws2_ntohl(std::uint32_t v) { return __builtin_bswap32(v); }
extern "C" std::uint16_t WINAPI ws2_ntohs(std::uint16_t v) { return __builtin_bswap16(v); }

void* resolveWs2_32(const ImportFunction& function) {
    static const std::unordered_map<std::uint16_t, void*> ordinals = {
        {1, fnPtr(&ws2_accept)}, {2, fnPtr(&ws2_bind)}, {3, fnPtr(&ws2_closesocket)}, {4, fnPtr(&ws2_connect)},
        {5, fnPtr(&ws2_getpeername)}, {6, fnPtr(&ws2_getsockname)}, {7, fnPtr(&ws2_getsockopt)},
        {10, fnPtr(&ws2_ioctlsocket)}, {11, fnPtr(&ws2_inet_addr)}, {13, fnPtr(&ws2_listen)},
        {14, fnPtr(&ws2_ntohl)}, {15, fnPtr(&ws2_ntohs)}, {16, fnPtr(&ws2_recv)}, {17, fnPtr(&ws2_recvfrom)},
        {18, fnPtr(&ws2_select)}, {19, fnPtr(&ws2_send)}, {20, fnPtr(&ws2_sendto)},
        {21, fnPtr(&ws2_setsockopt)}, {22, fnPtr(&ws2_shutdown)}, {23, fnPtr(&ws2_socket)},
        {111, fnPtr(&WSAGetLastError)}, {115, fnPtr(&WSAStartup)},
    };
    if (function.byOrdinal()) {
        const auto it = ordinals.find(*function.ordinal);
        return it == ordinals.end() ? nullptr : it->second;
    }
    if (!function.name) return nullptr;
    static const std::unordered_map<std::string, void*> names = {
        {"WSASetEvent", fnPtr(&WSASetEvent)}, {"WSASendTo", fnPtr(&WSASendTo)},
        {"WSAGetLastError", fnPtr(&WSAGetLastError)}, {"WSAStartup", fnPtr(&WSAStartup)},
    };
    const auto it = names.find(*function.name);
    return it == names.end() ? nullptr : it->second;
}

void* resolve(std::string_view dll, const ImportFunction& function) {
    std::string name = basenameLower(dll);
    if (name.find('.') == std::string::npos) {
        name += ".dll"; // "kernel32" is the same module as "kernel32.dll"
    }
    if (name.rfind("api-ms-win-", 0) == 0) {
        return resolveKernel32(function); // API sets forward to the core DLLs
    }
    if (name == "kernel32.dll") {
        return resolveKernel32(function);
    }
    if (name == "ntdll.dll") {
        if (function.name && *function.name == "NtQueryPerformanceCounter") {
            return fnPtr(&NtQueryPerformanceCounter);
        }
        if (function.name && *function.name == "RtlGetCurrentPeb") {
            return fnPtr(&RtlGetCurrentPeb);
        }
        if (function.name && *function.name == "mbstowcs") {
            return fnPtr(&linvx_mbstowcs);
        }
        return nullptr;
    }
    if (name == "psapi.dll") {
        if (!function.name) {
            return nullptr;
        }
        static const std::unordered_map<std::string, void*> psapiTable = {
            {"EnumProcesses", fnPtr(&EnumProcesses)},
            {"EnumProcessModules", fnPtr(&K32EnumProcessModules)},
            {"GetModuleFileNameExA", fnPtr(&K32GetModuleFileNameExA)},
            {"GetModuleFileNameExW", fnPtr(&K32GetModuleFileNameExW)},
            {"GetPerformanceInfo", fnPtr(&GetPerformanceInfo)},
        };
        const auto it = psapiTable.find(*function.name);
        return it == psapiTable.end() ? nullptr : it->second;
    }
    if (name == "winmm.dll") {
        return resolveWinmm(function);
    }
    if (name == "user32.dll") {
        return resolveUser32(function);
    }
    if (name == "gdi32.dll") {
        return resolveGdi32(function);
    }
    if (name == "d3d9.dll" || name == "d3d11.dll" || name == "dxgi.dll") {
        return resolveDxvkNative(dll, function);
    }
    if (name == "advapi32.dll") {
        return resolveAdvapi32(function);
    }
    if (name == "dsound.dll") {
        return resolveDsound(function);
    }
    if (name == "shfolder.dll") {
        return resolveShell32(function);
    }
    if (name == "shlwapi.dll") {
        return resolveShlwapi(function);
    }
    if (name == "shell32.dll") {
        return resolveShell32(function);
    }
    if (name == "ole32.dll") {
        return resolveOle32(function);
    }
    if (name == "oleaut32.dll") {
        return resolveOleaut32(function);
    }
    if (name == "wintrust.dll") {
        return resolveWinTrust(function);
    }
    if (name == "crypt32.dll") {
        return resolveCrypt32(function);
    }
    if (name == "mscoree.dll") {
        return resolveMscoree(function);
    }
    if (name == "ddraw.dll") {
        return resolveDdraw(function);
    }
    if (name == "powrprof.dll") {
        return resolvePowrprof(function);
    }
    if (name == "dinput8.dll") {
        return resolveDinput8(function);
    }
    if (name == "ws2_32.dll" || name == "mswsock.dll") {
        return resolveWs2_32(function);
    }
    if (name == "wininet.dll") {
        static const std::unordered_map<std::string, void*> wininetTable = {
            {"HttpAddRequestHeadersA", fnPtr(&HttpAddRequestHeadersA)},
            {"HttpSendRequestExA", fnPtr(&HttpSendRequestExA)},
            {"HttpEndRequestA", fnPtr(&HttpEndRequestA)},
            {"InternetCrackUrlA", fnPtr(&InternetCrackUrlA)},
            {"InternetCheckConnectionA", fnPtr(&InternetCheckConnectionA)},
            {"InternetGetConnectedState", fnPtr(&InternetGetConnectedState)},
            {"InternetWriteFile", fnPtr(&InternetWriteFile)},
            {"InternetReadFile", fnPtr(&InternetReadFile)},
            {"InternetQueryDataAvailable", fnPtr(&InternetQueryDataAvailable)},
            {"HttpSendRequestA", fnPtr(&HttpSendRequestA)},
            {"HttpOpenRequestA", fnPtr(&HttpOpenRequestA)},
            {"InternetCloseHandle", fnPtr(&InternetCloseHandle)},
            {"InternetConnectA", fnPtr(&InternetConnectA)},
            {"InternetOpenA", fnPtr(&InternetOpenA)},
        };
        if (function.name) {
            const auto it = wininetTable.find(*function.name);
            return it == wininetTable.end() ? nullptr : it->second;
        }
        return nullptr;
    }
    if (name.rfind("xinput", 0) == 0) {
        static const std::unordered_map<std::string, void*> xinputTable = {
            {"XInputGetState", fnPtr(&XInputGetState)},
            {"XInputSetState", fnPtr(&XInputSetState)},
            {"XInputGetCapabilities", fnPtr(&XInputGetCapabilities)},
            {"XInputEnable", fnPtr(&XInputEnable)},
            {"XInputGetBatteryInformation", fnPtr(&XInputGetBatteryInformation)},
            {"XInputGetKeystroke", fnPtr(&XInputGetKeystroke)},
            {"XInputGetDSoundAudioDeviceGuids", fnPtr(&XInputGetDSoundAudioDeviceGuids)},
            {"XInputGetAudioDeviceIds", fnPtr(&XInputGetAudioDeviceIds)},
        };
        if (function.name) {
            const auto it = xinputTable.find(*function.name);
            return it == xinputTable.end() ? nullptr : it->second;
        }
        return nullptr;
    }
    return nullptr;
}

} // namespace linvx::win32

