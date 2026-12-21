#include "linvx/win32.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <sys/mman.h>

#ifdef LINVX_HAVE_SDL2
#include <SDL.h>
#endif

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using HRESULT = std::int32_t;
using BOOL = int;
using DWORD = std::uint32_t;
using LONG = std::int32_t;
constexpr HRESULT kDsOk = 0;
constexpr HRESULT kDsErrInvalidParam = static_cast<HRESULT>(0x80070057u);
constexpr HRESULT makeDsHresult(unsigned code) {
    return static_cast<HRESULT>(0x88780000u | code);
}
constexpr HRESULT kDsErrControlUnavailable = makeDsHresult(30);
constexpr HRESULT kDsErrInvalidCall = makeDsHresult(50);
constexpr HRESULT kDsErrPrioLevelNeeded = makeDsHresult(70);
constexpr HRESULT kDsErrUnsupported = static_cast<HRESULT>(0x80004001u); // E_NOTIMPL
constexpr HRESULT kDsErrOutOfMemory = static_cast<HRESULT>(0x8007000eu);
constexpr HRESULT kDsErrAlreadyInitialized = makeDsHresult(130);
constexpr HRESULT kDsErrNoInterface = static_cast<HRESULT>(0x80004002u);

constexpr DWORD kDsCapsPrimaryBuffer = 0x00000001u;
constexpr DWORD kDsCapsLocSoftware = 0x00000008u;
constexpr DWORD kDsCapsCtrl3D = 0x00000010u;
constexpr DWORD kDsCapsCtrlFrequency = 0x00000020u;
constexpr DWORD kDsCapsCtrlPan = 0x00000040u;
constexpr DWORD kDsCapsCtrlVolume = 0x00000080u;
constexpr DWORD kDsCapsCtrlPositionNotify = 0x00000100u;
constexpr DWORD kDsCapsCtrlFx = 0x00000200u;
constexpr DWORD kDsCapsLocDefer = 0x00040000u;

constexpr DWORD kDsBlockFromWriteCursor = 0x00000001u;
constexpr DWORD kDsBlockEntireBuffer = 0x00000002u;
constexpr DWORD kDsStatusPlaying = 0x00000001u;
constexpr DWORD kDsStatusBufferLost = 0x00000002u; // unused, documents the bit
constexpr DWORD kDsStatusLooping = 0x00000004u;
constexpr DWORD kDsStatusLocSoftware = 0x00000010u;
constexpr DWORD kDsPlayLooping = 0x00000001u;
constexpr DWORD kDsPrioNormal = 1;
constexpr DWORD kDsPrioPriority = 2;
constexpr DWORD kDsPrioWritePrimary = 4;
constexpr DWORD kDsMinBufferBytes = 4;
constexpr DWORD kDsMaxBufferBytes = 0x0fffffffu;
constexpr DWORD kDsMinFrequency = 100;
constexpr DWORD kDsMaxFrequency = 200000;
constexpr LONG kDsVolumeMin = -10000;
constexpr LONG kDsVolumeMax = 0;
constexpr LONG kDsPanLeft = -10000;
constexpr LONG kDsPanRight = 10000;
constexpr DWORD kDsNotificationsMax = 100000u;
constexpr DWORD kDspnOffsetStop = 0xffffffffu;
constexpr DWORD kPrimaryBufferBytes = 0x4000;
constexpr DWORD kSpeakerStereoWide = 0x00140004u; // STEREO | (GEOMETRY_WIDE << 16)

DWORD defaultSpeakerConfig() {
    static const DWORD config = [] {
        if (const char* env = std::getenv("LINVX_SPEAKER_CONFIG"); env != nullptr && *env != '\0') {
            char* end = nullptr;
            const unsigned long parsed = std::strtoul(env, &end, 0);
            if (end != env) {
                return static_cast<DWORD>(parsed);
            }
        }
        return kSpeakerStereoWide;
    }();
    return config;
}

constexpr int kKindDirectSound8 = 1;
constexpr int kKindBuffer = 2;
constexpr int kKindCapture = 3;
constexpr int kKindDirectSound = 4;
constexpr int kKindNotify = 5;

bool traceEnabled() {
    static const bool enabled = std::getenv("LINVX_TRACE") != nullptr ||
                                std::getenv("LINVX_TRACE_DSOUND") != nullptr;
    return enabled;
}

bool traceAudioCall(std::atomic<unsigned>& counter, unsigned limit) {
    if (!traceEnabled()) return false;
    static const bool all = std::getenv("LINVX_TRACE_AUDIO_ALL") != nullptr;
    const unsigned n = counter.fetch_add(1, std::memory_order_relaxed);
    return all || n < limit || (n % 4096u) == 0u;
}
std::atomic<unsigned> g_traceLock{0};
std::atomic<unsigned> g_traceUnlock{0};
std::atomic<unsigned> g_traceGetPos{0};
std::atomic<unsigned> g_traceGetStatus{0};
std::atomic<unsigned> g_traceNotify{0};

extern "C" BOOL WINAPI SetEvent(void*);

struct NotifyPosition {
    DWORD offset = 0;
    void* event = nullptr;
};

struct FakeCom {
    void** vtable = nullptr;
    int refCount = 1;
    int kind = 0;
    DWORD flags = 0;
    DWORD bufferBytes = 0;
    std::vector<unsigned char> storage;
    std::vector<unsigned char> format; // copied WAVEFORMATEX
    DWORD playCursor = 0;
    DWORD writeCursor = 0;
    double playPosFrames = 0.0;
    DWORD status = 0;
    LONG volume = 0;
    // Linear playback gain in Q15 (32768 == unity), updated on volume changes
    // so the audio callback does not call pow() every mix pass.
    std::int32_t gainQ15 = 32768;
    LONG pan = 0;
    DWORD frequency = 44100;
    bool frequencyCustom = false;
    DWORD speakerConfig = kSpeakerStereoWide;
    DWORD prioLevel = kDsPrioNormal;
    DWORD avgBytesPerSec = 176400;
    std::uint16_t formatTag = 1;
    std::uint16_t numChannels = 2;
    std::uint16_t bitsPerSample = 16;
    std::uint16_t blockAlign = 4;
    std::uint32_t sampleRate = 44100;
    FakeCom* device = nullptr;        // owning DirectSound for buffers
    bool isPrimary = false;
    DWORD lockedBytes = 0;
    // Notify interface back-pointer and notification positions owned by buffer.
    FakeCom* notifyWrapper = nullptr;
    FakeCom* notifyOwner = nullptr;
    std::vector<NotifyPosition> notifications;
    // Playback timing for emulated cursor advancement.
    std::chrono::steady_clock::time_point playStart{};
    bool playing = false;
    DWORD playStartCursor = 0;
    std::uint64_t lastTotalBytes = 0;
    bool tracePositions = false;
};

std::mutex g_dsMu;
std::vector<FakeCom*> g_buffers;
std::once_flag g_serviceOnce;
std::atomic<bool> g_audioActive{false};
#ifdef LINVX_HAVE_SDL2
SDL_AudioDeviceID g_audioDevice = 0;
Uint32 g_audioRate = 0;
Uint16 g_audioChannels = 0;
std::atomic<unsigned> g_traceCallback{0};
void SDLCALL audioCallback(void*, Uint8* stream, int len);
#endif

constexpr unsigned char kSubFormatPcm[16] = {
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71,
};
constexpr unsigned char kSubFormatFloat[16] = {
    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71,
};

std::uint64_t nowNs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::int32_t gainQ15ForVolume(LONG volume) {
    const long scaled = std::lround(
        std::pow(10.0, static_cast<double>(volume) / 2000.0) * 32768.0);
    if (scaled < 0) return 0;
    if (scaled > 32768) return 32768;
    return static_cast<std::int32_t>(scaled);
}

DWORD bufferSizeLocked(const FakeCom* self) {
    if (self->storage.empty()) return self->bufferBytes;
    return static_cast<DWORD>(self->storage.size());
}

HRESULT parseAndStoreFormat(FakeCom* self, const void* format) {
    if (format == nullptr) {
        return kDsErrInvalidParam;
    }
    const auto* bytes = static_cast<const unsigned char*>(format);
    std::uint16_t tag = 0, channels = 0, align = 0, bits = 0, cbSize = 0;
    std::uint32_t rate = 0, avg = 0;
    std::memcpy(&tag, bytes + 0, 2);
    std::memcpy(&channels, bytes + 2, 2);
    std::memcpy(&rate, bytes + 4, 4);
    std::memcpy(&avg, bytes + 8, 4);
    std::memcpy(&align, bytes + 12, 2);
    std::memcpy(&bits, bytes + 14, 2);
    std::memcpy(&cbSize, bytes + 16, 2);

    if (tag != 1 && tag != 3 && tag != 0xfffe) {
        return kDsErrUnsupported;
    }
    if (bits < 8 || (bits % 8) != 0 || channels == 0 || rate == 0 || avg == 0 ||
        align != channels * (bits / 8)) {
        return kDsErrInvalidParam;
    }
    if (channels > 2 && tag != 0xfffe) {
        return kDsErrInvalidParam;
    }
    if (cbSize > 0x400u) {
        return kDsErrInvalidParam;
    }
    const std::size_t total = 18u + cbSize;
    if (tag == 0xfffe) {
        if (cbSize < 22u) {
            return kDsErrInvalidParam;
        }
        std::uint16_t validBits = 0;
        unsigned char subFormat[16]{};
        std::memcpy(&validBits, bytes + 18, 2);
        std::memcpy(subFormat, bytes + 24, 16);
        if (validBits > bits) {
            return kDsErrInvalidParam;
        }
        if (std::memcmp(subFormat, kSubFormatPcm, 16) != 0 &&
            std::memcmp(subFormat, kSubFormatFloat, 16) != 0) {
            return kDsErrInvalidParam;
        }
    }
    self->format.assign(bytes, bytes + total);
    self->formatTag = tag;
    self->numChannels = channels;
    self->sampleRate = rate;
    self->avgBytesPerSec = avg;
    self->blockAlign = align;
    self->bitsPerSample = bits;
    if (!self->frequencyCustom || self->frequency == 0) {
        self->frequency = rate;
    }
    return kDsOk;
}

void initDefaultFormat(FakeCom* self) {
    unsigned char wfx[18]{};
    const std::uint16_t tag = 1, channels = 2, align = 4, bits = 16, cbSize = 0;
    const std::uint32_t rate = 44100, avg = 176400;
    std::memcpy(wfx + 0, &tag, 2);
    std::memcpy(wfx + 2, &channels, 2);
    std::memcpy(wfx + 4, &rate, 4);
    std::memcpy(wfx + 8, &avg, 4);
    std::memcpy(wfx + 12, &align, 2);
    std::memcpy(wfx + 14, &bits, 2);
    std::memcpy(wfx + 16, &cbSize, 2);
    (void)parseAndStoreFormat(self, wfx);
}

void advanceCursorLocked(FakeCom* self, std::uint64_t now) {
    if (g_audioActive.load()) return;
    if (!self->playing || self->isPrimary) return;
    const DWORD size = bufferSizeLocked(self);
    if (size == 0) return;
    const std::uint64_t elapsed = now - static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            self->playStart.time_since_epoch()).count());
    const std::uint64_t total = (elapsed * self->avgBytesPerSec) / 1000000000ULL;
    const std::uint64_t prev = self->lastTotalBytes;
    if (total == prev) {
        return;
    }
    const bool looping = (self->status & kDsStatusLooping) != 0;
    const DWORD startCursor = self->playStartCursor % size;
    auto signalRange = [&](std::uint64_t from, std::uint64_t to) {
        if (to <= from) return;
        const std::uint64_t len = to - from;
        const DWORD start = static_cast<DWORD>((startCursor + from) % size);
        for (const NotifyPosition& n : self->notifications) {
            if (n.event == nullptr || n.offset == kDspnOffsetStop) continue;
            const DWORD off = n.offset;
            bool crossed = false;
            if (len >= size) {
                crossed = true;
            } else {
                const std::uint64_t end = static_cast<std::uint64_t>(start) + len;
                if (end <= size) {
                    crossed = (off >= start && off < static_cast<DWORD>(end));
                } else {
                    crossed = (off >= start || off < static_cast<DWORD>(end - size));
                }
            }
            if (crossed) (void)SetEvent(n.event);
        }
    };
    if (looping) {
        signalRange(prev, total);
        const DWORD pos = static_cast<DWORD>((startCursor + total) % size);
        self->playCursor = pos;
        self->writeCursor = pos;
    } else {
        const std::uint64_t remaining = size - startCursor;
        const std::uint64_t capped = std::min(total, remaining);
        if (prev < remaining && capped > prev) {
            signalRange(prev, capped);
        }
        if (total >= remaining) {
            self->playCursor = 0;
            self->writeCursor = 0;
            self->playing = false;
            self->status &= ~(kDsStatusPlaying | kDsStatusLooping);
            for (const NotifyPosition& n : self->notifications) {
                if (n.event != nullptr && n.offset == kDspnOffsetStop) {
                    (void)SetEvent(n.event);
                }
            }
        } else {
            const DWORD pos = static_cast<DWORD>((startCursor + total) % size);
            self->playCursor = pos;
            self->writeCursor = pos;
        }
    }
    self->lastTotalBytes = total;
}

void serviceLoop() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (g_audioActive.load()) continue;
        const std::uint64_t now = nowNs();
        std::lock_guard lock(g_dsMu);
        for (FakeCom* buf : g_buffers) {
            advanceCursorLocked(buf, now);
        }
    }
}

FILE* g_dumpRaw = nullptr;
FILE* g_dumpOut = nullptr;
FILE* g_dumpLog = nullptr;
bool g_dumpInitialized = false;
bool g_dumpEnabled = false;
std::uint64_t g_dumpSeq = 0;

void ensureAudioDumpLocked() {
    if (g_dumpInitialized) {
        return;
    }
    g_dumpInitialized = true;
    const char* prefix = std::getenv("LINVX_AUDIO_DUMP");
    if (prefix == nullptr || *prefix == '\0') {
        return;
    }
    const std::string rawPath = std::string(prefix) + "-raw.pcm";
    const std::string outPath = std::string(prefix) + "-out.pcm";
    const std::string logPath = std::string(prefix) + "-callbacks.log";
    g_dumpRaw = std::fopen(rawPath.c_str(), "wb");
    g_dumpOut = std::fopen(outPath.c_str(), "wb");
    g_dumpLog = std::fopen(logPath.c_str(), "w");
    if (g_dumpRaw == nullptr || g_dumpOut == nullptr || g_dumpLog == nullptr) {
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: failed to open audio dump files for prefix %s\n", prefix);
        }
        if (g_dumpRaw != nullptr) std::fclose(g_dumpRaw);
        if (g_dumpOut != nullptr) std::fclose(g_dumpOut);
        if (g_dumpLog != nullptr) std::fclose(g_dumpLog);
        g_dumpRaw = nullptr;
        g_dumpOut = nullptr;
        g_dumpLog = nullptr;
        return;
    }
    g_dumpEnabled = true;
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: audio dump -> %s-raw.pcm, %s-out.pcm, %s-callbacks.log\n",
                     prefix, prefix, prefix);
    }
}

bool openAudioLocked(FakeCom* self) {
#ifdef LINVX_HAVE_SDL2
    if (g_audioDevice != 0) {
        return g_audioActive.load();
    }
    if (self->bitsPerSample != 16 || self->numChannels < 1 || self->numChannels > 2 ||
        self->sampleRate == 0 ||
        (self->formatTag != 1 && self->formatTag != 0xfffe)) {
        return false;
    }
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: SDL_InitSubSystem(AUDIO) failed: %s\n", SDL_GetError());
        }
        return false;
    }
    // Open the device at its native 48 kHz stereo rate and resample the
    // title's buffer ourselves. Letting SDL/PipeWire resample a 44.1 kHz
    // callback stream produces uneven callback delivery and crackle.
    DWORD requestedRate = 48000;
    if (const char* env = std::getenv("LINVX_AUDIO_RATE"); env != nullptr && *env != '\0') {
        const unsigned long parsed = std::strtoul(env, nullptr, 0);
        if (parsed >= 8000 && parsed <= 192000) requestedRate = static_cast<DWORD>(parsed);
    }
    SDL_AudioSpec want{};
    want.freq = static_cast<int>(requestedRate);
    want.format = AUDIO_S16LSB;
    want.channels = 2;
    want.samples = 512;
    want.callback = &audioCallback;
    want.userdata = nullptr;
    SDL_AudioSpec have{};
    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(
        nullptr, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (dev == 0) {
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        }
        return false;
    }
    if (have.channels != 2) {
        SDL_CloseAudioDevice(dev);
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: SDL audio opened with %u channels; expected stereo\n",
                         have.channels);
        }
        return false;
    }
    g_audioDevice = dev;
    g_audioRate = static_cast<Uint32>(have.freq);
    g_audioChannels = have.channels;
    g_audioActive.store(true);
    SDL_PauseAudioDevice(dev, 0);
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: SDL audio opened rate=%u channels=%u samples=%u\n",
                     have.freq, have.channels, have.samples);
    }
    return true;
#else
    (void)self;
    return false;
#endif
}

#ifdef LINVX_HAVE_SDL2
void SDLCALL audioCallback(void*, Uint8* stream, int len) {
    if (len <= 0) return;
    static std::once_flag latencyOnce;
    std::call_once(latencyOnce, [] { preferCurrentThreadLatency(); });
    if (traceAudioCall(g_traceCallback, 8)) {
        std::fprintf(stderr, "linvx: SDL audio callback len=%d channels=%u rate=%u playing=%zu\n",
                     len, g_audioChannels, g_audioRate, g_buffers.size());
    }
    std::memset(stream, 0, static_cast<std::size_t>(len));
    if (g_audioChannels != 2 || g_audioRate == 0) return;
    const int outFrames = len / 4; // 16-bit stereo
    auto* out = reinterpret_cast<std::int16_t*>(stream);
    void* pending[64]{};
    int pendingCount = 0;
    auto appendPending = [&](void* event) {
        if (pendingCount < 64) pending[pendingCount++] = event;
        else (void)SetEvent(event);
    };
    bool dumpActive = false;
    std::vector<std::int16_t> rawCapture;
    DWORD captureStart = 0;
    DWORD captureEnd = 0;
    int notificationCount = 0;
    {
        std::lock_guard lock(g_dsMu);
        ensureAudioDumpLocked();
        dumpActive = g_dumpEnabled;
        if (dumpActive) {
            rawCapture.assign(static_cast<std::size_t>(outFrames) * 2u, 0);
        }
        FakeCom* captureSource = nullptr;
        for (FakeCom* self : g_buffers) {
            if (self->isPrimary || !self->playing ||
                (self->status & kDsStatusPlaying) == 0) {
                continue;
            }
            if (self->bitsPerSample != 16 || self->numChannels == 0 ||
                self->numChannels > 2 || self->sampleRate == 0) {
                continue;
            }
            const DWORD size = bufferSizeLocked(self);
            const DWORD bytesPerFrame = static_cast<DWORD>(self->numChannels) * 2u;
            if (size < bytesPerFrame || self->storage.size() < size) continue;
            const std::size_t totalFrames = size / bytesPerFrame;
            if (totalFrames == 0) continue;
            const bool looping = (self->status & kDsStatusLooping) != 0;
            const std::size_t sourceRate =
                self->frequency >= 100 && self->frequency <= 200000
                    ? static_cast<std::size_t>(self->frequency)
                    : static_cast<std::size_t>(self->sampleRate);
            const double step = static_cast<double>(sourceRate) /
                                static_cast<double>(g_audioRate);
            if (!(step > 0.0) || !std::isfinite(step)) continue;
            const std::int32_t gain = self->gainQ15;
            const unsigned char* const data = self->storage.data();
            const auto loadRawSample = [&](std::size_t frame, std::uint32_t channel) -> std::int16_t {
                const unsigned char* p = data + frame * bytesPerFrame + channel * 2u;
                return static_cast<std::int16_t>(static_cast<std::uint16_t>(p[0]) |
                                                 (static_cast<std::uint16_t>(p[1]) << 8));
            };
            const auto sampleAt = [&](long long frame, std::uint32_t channel) -> float {
                long long f = frame;
                if (looping) {
                    f %= static_cast<long long>(totalFrames);
                    if (f < 0) f += static_cast<long long>(totalFrames);
                } else {
                    if (f < 0) f = 0;
                    if (f >= static_cast<long long>(totalFrames)) {
                        f = static_cast<long long>(totalFrames) - 1;
                    }
                }
                return static_cast<float>(loadRawSample(static_cast<std::size_t>(f), channel));
            };
            const auto interpolate = [&](double pos, std::uint32_t channel) -> float {
                const long long base = static_cast<long long>(std::floor(pos));
                const float t = static_cast<float>(pos - static_cast<double>(base));
                if (t == 0.0f) return sampleAt(base, channel);
                // Catmull-Rom cubic interpolation: smooth enough to avoid
                // audible artifacts on 44.1 -> 48 kHz conversion.
                const float y0 = sampleAt(base - 1, channel);
                const float y1 = sampleAt(base, channel);
                const float y2 = sampleAt(base + 1, channel);
                const float y3 = sampleAt(base + 2, channel);
                const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
                const float b = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
                const float c = -0.5f * y0 + 0.5f * y2;
                return ((a * t + b) * t + c) * t + y1;
            };
            double pos = self->playPosFrames;
            if (!std::isfinite(pos)) pos = 0.0;
            if (looping) {
                pos = std::fmod(pos, static_cast<double>(totalFrames));
                if (pos < 0.0) pos += static_cast<double>(totalFrames);
            } else {
                pos = std::clamp(pos, 0.0, static_cast<double>(totalFrames));
            }
            const double startPos = pos;
            const double advance = static_cast<double>(outFrames) * step;
            const DWORD oldCursor =
                static_cast<DWORD>(static_cast<std::size_t>(std::floor(startPos)) % totalFrames) *
                bytesPerFrame;
            double endPos = startPos + advance;
            bool willStop = false;
            if (looping) {
                endPos = std::fmod(endPos, static_cast<double>(totalFrames));
                if (endPos < 0.0) endPos += static_cast<double>(totalFrames);
            } else if (endPos >= static_cast<double>(totalFrames)) {
                endPos = static_cast<double>(totalFrames);
                willStop = true;
            }
            const DWORD newCursor =
                willStop ? 0u
                         : static_cast<DWORD>(static_cast<std::size_t>(std::floor(endPos)) %
                                              totalFrames) *
                               bytesPerFrame;
            // Fire notifications for source bytes crossed by this callback.
            const std::uint64_t advanceBytes =
                static_cast<std::uint64_t>(std::llround(advance * static_cast<double>(bytesPerFrame)));
            if (looping && advanceBytes >= size) {
                for (const NotifyPosition& n : self->notifications) {
                    if (n.event != nullptr && n.offset != kDspnOffsetStop) {
                        appendPending(n.event);
                        ++notificationCount;
                    }
                }
            } else if (advanceBytes > 0) {
                const std::uint64_t begin = oldCursor;
                const std::uint64_t end = begin + advanceBytes;
                for (const NotifyPosition& n : self->notifications) {
                    if (n.event == nullptr || n.offset == kDspnOffsetStop) continue;
                    bool crossed = false;
                    if (end <= size) {
                        crossed = n.offset >= begin && n.offset < end;
                    } else if (looping) {
                        crossed = n.offset >= begin || n.offset < (end % size);
                    } else {
                        crossed = n.offset >= begin;
                    }
                    if (crossed) {
                        appendPending(n.event);
                        ++notificationCount;
                    }
                }
            }
            self->playPosFrames = endPos;
            self->playCursor = willStop ? 0u : newCursor;
            self->writeCursor = self->playCursor;
            if (willStop) {
                self->playing = false;
                self->status &= ~(kDsStatusPlaying | kDsStatusLooping);
                self->playPosFrames = 0.0;
                for (const NotifyPosition& n : self->notifications) {
                    if (n.event != nullptr && n.offset == kDspnOffsetStop) {
                        appendPending(n.event);
                        ++notificationCount;
                    }
                }
            }
            const bool captureThis = dumpActive && captureSource == nullptr;
            if (captureThis) {
                captureSource = self;
                captureStart = oldCursor;
                captureEnd = self->playCursor;
            }
            const int framesToRender = willStop
                ? std::min<int>(outFrames,
                                static_cast<int>(std::ceil((static_cast<double>(totalFrames) -
                                                            startPos) / step)))
                : outFrames;
            for (int f = 0; f < std::max(0, framesToRender); ++f) {
                const double p = startPos + static_cast<double>(f) * step;
                if (!looping && p >= static_cast<double>(totalFrames)) break;
                const float left = interpolate(p, 0);
                const float right = self->numChannels == 2 ? interpolate(p, 1) : left;
                if (captureThis) {
                    rawCapture[static_cast<std::size_t>(f) * 2u] =
                        static_cast<std::int16_t>(std::lround(left));
                    rawCapture[static_cast<std::size_t>(f) * 2u + 1u] =
                        static_cast<std::int16_t>(std::lround(right));
                }
                const float scaledLeft =
                    left * static_cast<float>(gain) / 32768.0f;
                const float scaledRight =
                    right * static_cast<float>(gain) / 32768.0f;
                const float l = static_cast<float>(out[f * 2]) + scaledLeft;
                const float r = static_cast<float>(out[f * 2 + 1]) + scaledRight;
                out[f * 2] = static_cast<std::int16_t>(
                    std::lround(std::clamp(l, -32768.0f, 32767.0f)));
                out[f * 2 + 1] = static_cast<std::int16_t>(
                    std::lround(std::clamp(r, -32768.0f, 32767.0f)));
            }
        }
    }
    for (int i = 0; i < pendingCount; ++i) {
        (void)SetEvent(pending[i]);
    }
    if (dumpActive && g_dumpRaw != nullptr && g_dumpOut != nullptr && g_dumpLog != nullptr &&
        rawCapture.size() == static_cast<std::size_t>(outFrames) * 2u) {
        std::fwrite(rawCapture.data(), sizeof(std::int16_t), rawCapture.size(), g_dumpRaw);
        std::fwrite(out, sizeof(std::int16_t), static_cast<std::size_t>(outFrames) * 2u, g_dumpOut);
        std::fflush(g_dumpRaw);
        std::fflush(g_dumpOut);
        double rawPeak = 0.0, rawSumSq = 0.0;
        double outPeak = 0.0, outSumSq = 0.0;
        for (int f = 0; f < outFrames; ++f) {
            const double rl = rawCapture[static_cast<std::size_t>(f) * 2u];
            const double rr = rawCapture[static_cast<std::size_t>(f) * 2u + 1u];
            rawPeak = std::max(rawPeak, std::max(std::fabs(rl), std::fabs(rr)));
            rawSumSq += rl * rl + rr * rr;
            const double ol = out[f * 2];
            const double orr = out[f * 2 + 1];
            outPeak = std::max(outPeak, std::max(std::fabs(ol), std::fabs(orr)));
            outSumSq += ol * ol + orr * orr;
        }
        const double samples = outFrames > 0 ? static_cast<double>(outFrames) * 2.0 : 1.0;
        const double rawRms = std::sqrt(rawSumSq / samples);
        const double outRms = std::sqrt(outSumSq / samples);
        ++g_dumpSeq;
        const double tMs = static_cast<double>(nowNs()) / 1e6;
        std::fprintf(g_dumpLog,
                     "cb %llu t_ms=%.2f start=%u end=%u notif=%d raw_peak=%.0f raw_rms=%.2f "
                     "out_peak=%.0f out_rms=%.2f\n",
                     static_cast<unsigned long long>(g_dumpSeq), tMs, captureStart, captureEnd,
                     notificationCount, rawPeak, rawRms, outPeak, outRms);
        std::fflush(g_dumpLog);
    }
}
#endif

void ensureService() {
    std::call_once(g_serviceOnce, [] { std::thread(serviceLoop).detach(); });
}

// --- tiny ret-$n stubs for the rarely used vtable slots ----------------------

std::mutex g_stubMu;
unsigned char* g_arena = nullptr;
std::size_t g_arenaUsed = 0;
std::unordered_map<std::uint32_t, void*> g_retStubs;

void* stubReturning(std::uint32_t stackBytesToPop) {
    std::lock_guard lock(g_stubMu);
    if (auto it = g_retStubs.find(stackBytesToPop); it != g_retStubs.end()) {
        return it->second;
    }
    if (g_arena == nullptr) {
        void* mapped = ::mmap(nullptr, 64 * 1024, PROT_READ | PROT_WRITE | PROT_EXEC,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped == MAP_FAILED) {
            return nullptr;
        }
        g_arena = static_cast<unsigned char*>(mapped);
    }
    unsigned char* code = g_arena + g_arenaUsed;
    code[0] = 0xB8; // mov $0,%eax
    code[1] = code[2] = code[3] = code[4] = 0;
    code[5] = 0xC2; // ret $imm16
    code[6] = static_cast<unsigned char>(stackBytesToPop & 0xff);
    code[7] = static_cast<unsigned char>((stackBytesToPop >> 8) & 0xff);
    __builtin___clear_cache(reinterpret_cast<char*>(code), reinterpret_cast<char*>(code + 8));
    g_arenaUsed += 16;
    g_retStubs.emplace(stackBytesToPop, code);
    return code;
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

void** bufferTable();
void** directSoundTable();
void** notifyTable();

// Interface identifiers used by QueryInterface.
constexpr unsigned char kIidIUnknown[16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46,
};
constexpr unsigned char kIidDirectSound[16] = {
    0x83, 0xfa, 0x9a, 0x27, 0x81, 0x49, 0xce, 0x11,
    0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60,
};
constexpr unsigned char kIidDirectSound8[16] = {
    0x93, 0x7e, 0x0a, 0xc5, 0x95, 0xf3, 0x34, 0x48,
    0x9e, 0xf6, 0x7f, 0xa9, 0x9d, 0xe5, 0x09, 0x66,
};
constexpr unsigned char kIidDirectSoundBuffer[16] = {
    0x85, 0xfa, 0x9a, 0x27, 0x81, 0x49, 0xce, 0x11,
    0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60,
};
constexpr unsigned char kIidDirectSoundBuffer8[16] = {
    0x49, 0xa4, 0x25, 0x68, 0x24, 0x75, 0x82, 0x4d,
    0x92, 0x0f, 0x99, 0xb3, 0x6a, 0x55, 0xe1, 0x38,
};
constexpr unsigned char kIidDirectSoundCapture[16] = {
    0x81, 0x07, 0x21, 0xb0, 0xcd, 0x89, 0xd0, 0x11,
    0xaf, 0x08, 0x00, 0xa0, 0xc9, 0x25, 0xcd, 0x16,
};
// IID_IDirectSoundNotify {B0210783-89CD-11D0-AF08-00A0C925CD16}
constexpr unsigned char kIidDirectSoundNotify[16] = {
    0x83, 0x07, 0x21, 0xb0, 0xcd, 0x89, 0xd0, 0x11,
    0xaf, 0x08, 0x00, 0xa0, 0xc9, 0x25, 0xcd, 0x16,
};

bool isIid(const void* riid, const unsigned char* iid) {
    return riid != nullptr && std::memcmp(riid, iid, 16) == 0;
}

void releaseRefLocked(FakeCom* self);

void destroyComLocked(FakeCom* self) {
    FakeCom* owner = nullptr;
    FakeCom* device = nullptr;
    if (self->kind == kKindNotify) {
        owner = self->notifyOwner;
        if (owner != nullptr && owner->notifyWrapper == self) {
            owner->notifyWrapper = nullptr;
        }
    } else if (self->kind == kKindBuffer) {
        device = self->device;
        self->device = nullptr;
        g_buffers.erase(std::remove(g_buffers.begin(), g_buffers.end(), self),
                        g_buffers.end());
    }
    delete self;
    if (owner != nullptr) {
        releaseRefLocked(owner);
    }
    if (device != nullptr) {
        releaseRefLocked(device);
    }
}

void releaseRefLocked(FakeCom* self) {
    if (self == nullptr) {
        return;
    }
    if (--self->refCount > 0) {
        return;
    }
    destroyComLocked(self);
}

// --- IUnknown ------------------------------------------------------------------
// All COM methods are stdcall with `this` as the first stack argument.

const char* iidName(const void* riid) {
    if (riid == nullptr) return "null";
    if (isIid(riid, kIidIUnknown)) return "IUnknown";
    if (isIid(riid, kIidDirectSound)) return "IDirectSound";
    if (isIid(riid, kIidDirectSound8)) return "IDirectSound8";
    if (isIid(riid, kIidDirectSoundBuffer)) return "IDirectSoundBuffer";
    if (isIid(riid, kIidDirectSoundBuffer8)) return "IDirectSoundBuffer8";
    if (isIid(riid, kIidDirectSoundCapture)) return "IDirectSoundCapture";
    if (isIid(riid, kIidDirectSoundNotify)) return "IDirectSoundNotify";
    return "unknown";
}

extern "C" HRESULT WINAPI fakeQueryInterface(FakeCom* self, const void* riid, void** out) {
    auto finish = [&](HRESULT hr) -> HRESULT {
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: QI kind=%d iid=%s hr=0x%08x out=%p\n",
                         self != nullptr ? self->kind : -1, iidName(riid),
                         static_cast<unsigned>(hr), out != nullptr ? *out : nullptr);
        }
        return hr;
    };
    if (out == nullptr) {
        return finish(kDsErrInvalidParam);
    }
    *out = nullptr;
    if (self == nullptr || riid == nullptr) {
        return finish(kDsErrInvalidParam);
    }
    std::lock_guard lock(g_dsMu);
    if (self->kind == kKindBuffer) {
        if (isIid(riid, kIidDirectSoundNotify)) {
            if (self->isPrimary || (self->flags & kDsCapsCtrlPositionNotify) == 0) {
                return finish(kDsErrNoInterface);
            }
            if (self->notifyWrapper == nullptr) {
                auto* wrapper = new FakeCom();
                wrapper->kind = kKindNotify;
                wrapper->vtable = notifyTable();
                wrapper->notifyOwner = self;
                wrapper->refCount = 1;
                self->notifyWrapper = wrapper;
                ++self->refCount; // wrapper keeps the buffer alive
            } else {
                ++self->notifyWrapper->refCount;
            }
            *out = self->notifyWrapper;
            return finish(kDsOk);
        }
        if (isIid(riid, kIidIUnknown) || isIid(riid, kIidDirectSoundBuffer) ||
            (isIid(riid, kIidDirectSoundBuffer8) && !self->isPrimary)) {
            ++self->refCount;
            *out = self;
            return finish(kDsOk);
        }
        return finish(kDsErrNoInterface);
    }
    if (self->kind == kKindNotify) {
        if (isIid(riid, kIidIUnknown) || isIid(riid, kIidDirectSoundNotify)) {
            ++self->refCount;
            *out = self;
            return finish(kDsOk);
        }
        return finish(kDsErrNoInterface);
    }
    if (self->kind == kKindDirectSound8) {
        if (isIid(riid, kIidIUnknown) || isIid(riid, kIidDirectSound) ||
            isIid(riid, kIidDirectSound8)) {
            ++self->refCount;
            *out = self;
            return finish(kDsOk);
        }
        return finish(kDsErrNoInterface);
    }
    if (self->kind == kKindDirectSound) {
        if (isIid(riid, kIidIUnknown) || isIid(riid, kIidDirectSound)) {
            ++self->refCount;
            *out = self;
            return finish(kDsOk);
        }
        return finish(kDsErrNoInterface);
    }
    if (self->kind == kKindCapture) {
        if (isIid(riid, kIidIUnknown) || isIid(riid, kIidDirectSoundCapture)) {
            ++self->refCount;
            *out = self;
            return finish(kDsOk);
        }
        return finish(kDsErrNoInterface);
    }
    return finish(kDsErrNoInterface);
}
extern "C" std::uint32_t WINAPI fakeAddRef(FakeCom* self) {
    if (self == nullptr) {
        return 0;
    }
    std::lock_guard lock(g_dsMu);
    return static_cast<std::uint32_t>(++self->refCount);
}
extern "C" std::uint32_t WINAPI fakeRelease(FakeCom* self) {
    if (self == nullptr) {
        return 0;
    }
    std::lock_guard lock(g_dsMu);
    const std::uint32_t remaining = static_cast<std::uint32_t>(--self->refCount);
    if (remaining == 0) {
        destroyComLocked(self);
    }
    return remaining;
}

// --- IDirectSoundNotify ----------------------------------------------------------

extern "C" HRESULT WINAPI notifySetNotificationPositions(FakeCom* self, DWORD count,
                                                          const void* positions) {
    if (self == nullptr || self->kind != kKindNotify) {
        return kDsErrInvalidParam;
    }
    if (count > kDsNotificationsMax) {
        return kDsErrInvalidParam;
    }
    if (count > 0 && positions == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    FakeCom* owner = self->notifyOwner;
    if (owner == nullptr || owner->kind != kKindBuffer) {
        return kDsErrInvalidParam;
    }
    const DWORD bufferBytes = bufferSizeLocked(owner);
    if (count > 0) {
        const auto* entries = static_cast<const DWORD*>(positions);
        for (DWORD i = 0; i < count; ++i) {
            const DWORD offset = entries[i * 2];
            const auto event = reinterpret_cast<void*>(
                static_cast<std::uintptr_t>(entries[i * 2 + 1]));
            if (event == nullptr) {
                return kDsErrInvalidParam;
            }
            if (offset != kDspnOffsetStop && offset >= bufferBytes) {
                return kDsErrInvalidParam;
            }
        }
    }
    owner->notifications.clear();
    if (count > 0) {
        const auto* entries = static_cast<const DWORD*>(positions);
        owner->notifications.reserve(count);
        for (DWORD i = 0; i < count; ++i) {
            NotifyPosition np;
            np.offset = entries[i * 2];
            np.event = reinterpret_cast<void*>(static_cast<std::uintptr_t>(entries[i * 2 + 1]));
            owner->notifications.push_back(np);
            if (traceAudioCall(g_traceNotify, 128)) {
                std::fprintf(stderr, "linvx: SetNotificationPositions[%u] offset=%u event=%p (buffer bytes=%zu playing=%d status=0x%x cursor=%u)\n",
                             i, np.offset, np.event, owner->storage.size(), owner->playing ? 1 : 0,
                             owner->status, owner->playCursor);
            }
        }
    }
    return kDsOk;
}

// --- IDirectSoundBuffer slots (real DX8 vtable order) -------------------------

extern "C" HRESULT WINAPI bufferGetCaps(FakeCom* self, void* caps) {
    if (caps == nullptr) {
        return kDsErrInvalidParam;
    }
    auto* out = static_cast<DWORD*>(caps);
    const DWORD declared = out[0];
    if (declared < 20u) {
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: bufferGetCaps size=%u -> invalid\n", declared);
        }
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::memset(caps, 0, 20);
    out[0] = declared;
    out[1] = self->flags | kDsCapsLocSoftware;
    out[2] = bufferSizeLocked(self);
    out[3] = 0;
    out[4] = 0;
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferGetCaps size=%u flags=0x%x bytes=%u -> ok\n",
                     declared, out[1], out[2]);
    }
    return kDsOk;
}

extern "C" HRESULT WINAPI bufferGetCurrentPosition(FakeCom* self, DWORD* play, DWORD* write) {
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    advanceCursorLocked(self, nowNs());
    if (play != nullptr) *play = self->playCursor;
    if (write != nullptr) *write = self->writeCursor;
    if (traceAudioCall(g_traceGetPos, 64)) {
        std::fprintf(stderr, "linvx: bufferGetCurrentPosition play=%u write=%u status=0x%x playing=%d\n",
                     self->playCursor, self->writeCursor, self->status, self->playing ? 1 : 0);
    }
    return kDsOk;
}

extern "C" HRESULT WINAPI bufferGetFormat(FakeCom* self, void* format, DWORD wfsize,
                                          DWORD* written) {
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    const DWORD required = static_cast<DWORD>(self->format.size());
    auto finish = [&](HRESULT hr) -> HRESULT {
        if (traceEnabled()) {
            std::fprintf(stderr,
                         "linvx: bufferGetFormat format=%p wfsize=%u required=%u written=%ld "
                         "-> hr=0x%08x\n",
                         format, wfsize, required,
                         written != nullptr ? static_cast<long>(*written) : -1L,
                         static_cast<unsigned>(hr));
        }
        return hr;
    };
    if (format == nullptr) {
        if (written == nullptr) {
            return finish(kDsErrInvalidParam);
        }
        *written = required;
        return finish(kDsOk);
    }
    if (wfsize >= required) {
        if (required != 0) {
            std::memcpy(format, self->format.data(), required);
        }
        if (written != nullptr) *written = required;
        return finish(kDsOk);
    }
    if (wfsize != 0) {
        std::memcpy(format, self->format.data(), wfsize);
    }
    if (written != nullptr) *written = wfsize;
    return finish(kDsErrInvalidParam);
}

extern "C" HRESULT WINAPI bufferGetVolume(FakeCom* self, LONG* out) {
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferGetVolume flags=0x%x out=%p\n",
                     self != nullptr ? self->flags : 0u, out);
    }
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if ((self->flags & kDsCapsCtrlVolume) == 0) {
        return kDsErrControlUnavailable;
    }
    if (out == nullptr) {
        return kDsErrInvalidParam;
    }
    *out = self->volume;
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferGetPan(FakeCom* self, LONG* out) {
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferGetPan flags=0x%x out=%p\n",
                     self != nullptr ? self->flags : 0u, out);
    }
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if ((self->flags & kDsCapsCtrlPan) == 0) {
        return kDsErrControlUnavailable;
    }
    if (out == nullptr) {
        return kDsErrInvalidParam;
    }
    *out = self->pan;
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferGetFrequency(FakeCom* self, DWORD* out) {
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferGetFrequency flags=0x%x out=%p\n",
                     self != nullptr ? self->flags : 0u, out);
    }
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if (out == nullptr) {
        return kDsErrInvalidParam;
    }
    *out = self->frequency;
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferGetStatus(FakeCom* self, DWORD* out) {
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if (out == nullptr) {
        return kDsErrInvalidParam;
    }
    advanceCursorLocked(self, nowNs());
    DWORD result = 0;
    if (self->playing || (self->status & kDsStatusPlaying) != 0) {
        result |= kDsStatusPlaying;
        if ((self->status & kDsStatusLooping) != 0) {
            result |= kDsStatusLooping;
        }
    }
    if ((self->flags & kDsCapsLocDefer) != 0) {
        result |= kDsStatusLocSoftware;
    }
    *out = result;
    if (traceAudioCall(g_traceGetStatus, 32)) {
        std::fprintf(stderr, "linvx: bufferGetStatus -> 0x%x cursor=%u playing=%d\n",
                     result, self->playCursor, self->playing ? 1 : 0);
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferInitialize(FakeCom*, void*, const void*) {
    return kDsErrAlreadyInitialized;
}

extern "C" HRESULT WINAPI bufferLock(FakeCom* self, DWORD offset, DWORD size, void** audio1,
                                     DWORD* size1, void** audio2, DWORD* size2, DWORD flags) {
    if (audio1 == nullptr || size1 == nullptr) {
        return kDsErrInvalidParam;
    }
    *audio1 = nullptr;
    *size1 = 0;
    if (audio2 != nullptr) *audio2 = nullptr;
    if (size2 != nullptr) *size2 = 0;
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if (self->isPrimary) {
        if (self->device == nullptr || self->device->prioLevel != kDsPrioWritePrimary) {
            return kDsErrPrioLevelNeeded;
        }
    }
    advanceCursorLocked(self, nowNs());
    if (self->storage.empty()) {
        return kDsErrInvalidParam;
    }
    const DWORD total = static_cast<DWORD>(self->storage.size());
    if (total == 0) {
        return kDsErrInvalidParam;
    }
    if ((flags & kDsBlockFromWriteCursor) != 0) {
        offset = self->writeCursor % total;
    }
    if ((flags & kDsBlockEntireBuffer) != 0) {
        size = total;
    }
    if (offset >= total || size > total) {
        if (traceEnabled()) {
            std::fprintf(stderr,
                         "linvx: bufferLock invalid flags=0x%x off=%u size=%u total=%u cursor=%u\n",
                         flags, offset, size, total, self->playCursor);
        }
        return kDsErrInvalidParam;
    }
    const DWORD first = std::min<DWORD>(size, total - offset);
    *audio1 = self->storage.data() + offset;
    *size1 = first;
    if (audio2 != nullptr) {
        *audio2 = first < size ? self->storage.data() : nullptr;
    }
    if (size2 != nullptr) {
        *size2 = first < size ? size - first : 0;
    }
    if (size > 0xffffffffu - self->lockedBytes) {
        self->lockedBytes = 0xffffffffu;
    } else {
        self->lockedBytes += size;
    }
    if (traceAudioCall(g_traceLock, 64)) {
        std::fprintf(stderr,
                     "linvx: bufferLock flags=0x%x off=%u size=%u -> size1=%u size2=%u "
                     "writeCursor=%u playCursor=%u playing=%d\n",
                     flags, offset, size, first,
                     size2 != nullptr ? *size2 : 0u, self->writeCursor, self->playCursor,
                     self->playing ? 1 : 0);
    }
    return kDsOk;
}

extern "C" HRESULT WINAPI bufferPlay(FakeCom* self, DWORD reserved1, DWORD, DWORD flags) {
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    if (reserved1 != 0) {
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: DSound Play invalid reserved1=%u\n", reserved1);
        }
        return kDsErrInvalidParam;
    }
    ensureService();
    std::lock_guard lock(g_dsMu);
    const DWORD size = bufferSizeLocked(self);
    if (self->isPrimary) {
        if ((flags & kDsPlayLooping) == 0) {
            return kDsErrInvalidParam;
        }
        self->status = kDsStatusPlaying | kDsStatusLooping;
        return kDsOk;
    }
    if (size == 0) return kDsErrInvalidParam;
    (void)openAudioLocked(self);
    const bool wasPlaying = self->playing;
    if ((flags & kDsPlayLooping) != 0) self->status |= kDsStatusLooping;
    else self->status &= ~kDsStatusLooping;
    self->status |= kDsStatusPlaying;
    if (!wasPlaying) {
        self->playing = true;
        self->playStart = std::chrono::steady_clock::now();
        self->playStartCursor = self->playCursor % size;
        self->playCursor = self->playStartCursor;
        self->writeCursor = self->playCursor;
        const DWORD bytesPerFrame = self->numChannels != 0 ? self->blockAlign : 1u;
        self->playPosFrames = bytesPerFrame != 0
                                  ? static_cast<double>(self->playCursor) / bytesPerFrame
                                  : 0.0;
        self->lastTotalBytes = 0;
        if (traceEnabled()) {
            std::fprintf(stderr,
                         "linvx: DSound Play(bytes=%u flags=0x%x cursor=%u loop=%d volume=%d pan=%d "
                         "freq=%u fmt=%u ch=%u rate=%u bits=%u\n",
                         size, flags, self->playCursor, (flags & kDsPlayLooping) ? 1 : 0,
                         self->volume, self->pan, self->frequency, self->formatTag,
                         self->numChannels, self->sampleRate, self->bitsPerSample);
        }
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferSetCurrentPosition(FakeCom* self, DWORD position) {
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if (self->isPrimary) {
        return kDsErrInvalidCall;
    }
    const DWORD size = bufferSizeLocked(self);
    if (size == 0 || position >= size) {
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: bufferSetCurrentPosition(%u) invalid size=%u\n",
                         position, size);
        }
        return kDsErrInvalidParam;
    }
    const DWORD align = self->blockAlign != 0 ? self->blockAlign : 1u;
    position -= position % align;
    self->playCursor = position;
    self->writeCursor = position;
    if (self->numChannels != 0 && self->blockAlign != 0) {
        self->playPosFrames = static_cast<double>(position) /
                              static_cast<double>(self->blockAlign);
    }
    if (self->playing) {
        self->playStart = std::chrono::steady_clock::now();
        self->playStartCursor = self->playCursor;
        self->lastTotalBytes = 0;
    }
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferSetCurrentPosition(%u) playing=%d status=0x%x\n",
                     position, self->playing ? 1 : 0, self->status);
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferSetFormat(FakeCom* self, const void* format) {
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    if (traceEnabled() && format != nullptr) {
        const auto* b = static_cast<const unsigned char*>(format);
        std::uint16_t tag = 0, ch = 0, bits = 0;
        std::uint32_t rate = 0, avg = 0;
        std::uint16_t align = 0, cbSize = 0, validBits = 0;
        std::uint32_t channelMask = 0;
        std::memcpy(&tag, b, 2);
        std::memcpy(&ch, b + 2, 2);
        std::memcpy(&rate, b + 4, 4);
        std::memcpy(&avg, b + 8, 4);
        std::memcpy(&align, b + 12, 2);
        std::memcpy(&bits, b + 14, 2);
        std::memcpy(&cbSize, b + 16, 2);
        if (cbSize >= 22) {
            std::memcpy(&validBits, b + 18, 2);
            std::memcpy(&channelMask, b + 20, 4);
        }
        std::fprintf(stderr,
                     "linvx: bufferSetFormat kind=%d flags=0x%x bytes=%u tag=0x%x ch=%u rate=%u "
                     "avg=%u align=%u bits=%u cbSize=%u validBits=%u mask=0x%x\n",
                     self->kind, self->flags, self->bufferBytes, tag, ch, rate, avg, align, bits,
                     cbSize, validBits, channelMask);
    }
    std::lock_guard lock(g_dsMu);
    HRESULT hr = kDsOk;
    if (!self->isPrimary) {
        hr = kDsErrInvalidCall;
    } else if (self->device == nullptr) {
        hr = kDsErrInvalidCall;
    } else if (self->device->prioLevel == kDsPrioNormal) {
        hr = kDsErrPrioLevelNeeded;
    } else if (format == nullptr) {
        hr = kDsErrInvalidParam;
    } else {
        hr = parseAndStoreFormat(self, format);
    }
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferSetFormat -> hr=0x%08x\n",
                     static_cast<unsigned>(hr));
    }
    return hr;
}
extern "C" HRESULT WINAPI bufferSetVolume(FakeCom* self, LONG volume) {
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferSetVolume(%d) flags=0x%x\n", volume,
                     self != nullptr ? self->flags : 0u);
    }
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if ((self->flags & kDsCapsCtrlVolume) == 0) {
        return kDsErrControlUnavailable;
    }
    if (volume > kDsVolumeMax || volume < kDsVolumeMin) {
        return kDsErrInvalidParam;
    }
    self->volume = volume;
    self->gainQ15 = gainQ15ForVolume(volume);
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferSetVolume(%d) playing=%d status=0x%x\n",
                     volume, self->playing ? 1 : 0, self->status);
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferSetPan(FakeCom* self, LONG pan) {
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferSetPan(%d) flags=0x%x\n", pan,
                     self != nullptr ? self->flags : 0u);
    }
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if ((self->flags & kDsCapsCtrlPan) == 0) {
        return kDsErrControlUnavailable;
    }
    if (pan > kDsPanRight || pan < kDsPanLeft) {
        return kDsErrInvalidParam;
    }
    self->pan = pan;
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferSetPan(%d) playing=%d\n", pan,
                     self->playing ? 1 : 0);
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferSetFrequency(FakeCom* self, DWORD frequency) {
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferSetFrequency(%u) flags=0x%x\n", frequency,
                     self != nullptr ? self->flags : 0u);
    }
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if (self->isPrimary || (self->flags & kDsCapsCtrlFrequency) == 0) {
        return kDsErrControlUnavailable;
    }
    if (frequency == 0) {
        frequency = self->sampleRate;
    }
    if (frequency < kDsMinFrequency || frequency > kDsMaxFrequency) {
        return kDsErrInvalidParam;
    }
    self->frequency = frequency;
    self->frequencyCustom = frequency != self->sampleRate;
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: bufferSetFrequency(%u) playing=%d\n", frequency,
                     self->playing ? 1 : 0);
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferStop(FakeCom* self) {
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    std::vector<void*> stopEvents;
    {
        std::lock_guard lock(g_dsMu);
        const bool wasActive = self->playing || (self->status & (kDsStatusPlaying | kDsStatusLooping)) != 0;
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: bufferStop status=0x%x cursor=%u playing=%d\n",
                         self->status, self->playCursor, self->playing ? 1 : 0);
        }
        if (wasActive) {
            self->playing = false;
            self->status = 0;
            if (!self->isPrimary) {
                self->writeCursor = self->playCursor;
                self->lastTotalBytes = 0;
            }
            for (const NotifyPosition& n : self->notifications) {
                if (n.offset == kDspnOffsetStop && n.event != nullptr) {
                    stopEvents.push_back(n.event);
                }
            }
        } else {
            self->playing = false;
            self->status = 0;
        }
    }
    for (void* event : stopEvents) {
        (void)SetEvent(event);
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferUnlock(FakeCom* self, void* p1, DWORD x1, void* p2, DWORD x2) {
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    if (traceAudioCall(g_traceUnlock, 16)) {
        std::fprintf(stderr, "linvx: bufferUnlock\n");
    }
    if (p2 == nullptr) {
        x2 = 0;
    }
    std::lock_guard lock(g_dsMu);
    const unsigned char* base = self->storage.data();
    const DWORD total = static_cast<DWORD>(self->storage.size());
    auto validateRange = [&](void* ptr, DWORD bytes) -> bool {
        if (ptr == nullptr) {
            return bytes == 0;
        }
        if (base == nullptr || ptr < base ||
            reinterpret_cast<const unsigned char*>(ptr) >= base + total) {
            return false;
        }
        const std::uintptr_t offset = reinterpret_cast<const unsigned char*>(ptr) - base;
        if (offset > total || bytes > total - offset) {
            return false;
        }
        return true;
    };
    if (!validateRange(p1, x1) || !validateRange(p2, x2)) {
        return kDsErrInvalidParam;
    }
    DWORD releaseBytes = x1;
    if (releaseBytes > 0xffffffffu - x2) releaseBytes = 0xffffffffu;
    else releaseBytes += x2;
    if (releaseBytes >= self->lockedBytes) self->lockedBytes = 0;
    else self->lockedBytes -= releaseBytes;
    return kDsOk;
}
extern "C" HRESULT WINAPI bufferRestore(FakeCom* self) {
    return self != nullptr ? kDsOk : kDsErrInvalidParam;
}

// --- IDirectSound8 slots ------------------------------------------------------

extern "C" HRESULT WINAPI dsoundCreateSoundBuffer(FakeCom* self, const void* desc, void** out,
                                                  void*) {
    if (out == nullptr) {
        return kDsErrInvalidParam;
    }
    *out = nullptr;
    if (desc == nullptr) {
        return kDsErrInvalidParam;
    }
    const auto* d = static_cast<const DWORD*>(desc);
    const DWORD descSize = d[0];
    const DWORD descFlags = d[1];
    const DWORD descBytes = d[2];
    const DWORD descReserved = d[3];
    const void* wfx = nullptr;
    std::memcpy(&wfx, static_cast<const unsigned char*>(desc) + 16, sizeof(wfx));
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: CreateSoundBuffer desc flags=0x%x bytes=%u\n",
                     descFlags, descBytes);
    }
    if (self == nullptr ||
        (self->kind != kKindDirectSound8 && self->kind != kKindDirectSound)) {
        return kDsErrInvalidParam;
    }
    if (descSize != 20u && descSize != 36u) {
        return kDsErrInvalidParam;
    }
    if (descReserved != 0) {
        return kDsErrInvalidParam;
    }
    if ((descFlags & kDsCapsPrimaryBuffer) != 0) {
        if (wfx != nullptr || descBytes != 0) {
            return kDsErrInvalidParam;
        }
        if ((descFlags & kDsCapsCtrlFx) != 0) {
            return kDsErrInvalidParam;
        }
    } else {
        if (wfx == nullptr) {
            return kDsErrInvalidParam;
        }
        if (descBytes < kDsMinBufferBytes || descBytes > kDsMaxBufferBytes) {
            return kDsErrInvalidParam;
        }
    }
    std::lock_guard lock(g_dsMu);
    auto* obj = new (std::nothrow) FakeCom();
    if (obj == nullptr) {
        return kDsErrOutOfMemory;
    }
    obj->kind = kKindBuffer;
    obj->vtable = bufferTable();
    obj->flags = descFlags;
    obj->bufferBytes = descBytes;
    obj->isPrimary = (descFlags & kDsCapsPrimaryBuffer) != 0;
    if (obj->isPrimary) {
        try {
            obj->storage.resize(kPrimaryBufferBytes, 0);
        } catch (const std::bad_alloc&) {
            delete obj;
            return kDsErrOutOfMemory;
        }
        initDefaultFormat(obj);
    } else {
        const HRESULT formatHr = parseAndStoreFormat(obj, wfx);
        if (formatHr != kDsOk) {
            delete obj;
            return formatHr;
        }
        if (self->kind == kKindDirectSound8 && (descFlags & kDsCapsCtrl3D) != 0) {
            if (obj->numChannels != 1 || (descFlags & kDsCapsCtrlPan) != 0) {
                delete obj;
                return kDsErrInvalidParam;
            }
        }
        try {
            obj->storage.resize(descBytes, 0);
        } catch (const std::bad_alloc&) {
            delete obj;
            return kDsErrOutOfMemory;
        }
    }
    obj->device = self;
    ++self->refCount;
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: CreateSoundBuffer(bytes=%u flags=0x%x)\n",
                     obj->bufferBytes, obj->flags);
    }
    g_buffers.push_back(obj);
    *out = obj;
    return kDsOk;
}

extern "C" HRESULT WINAPI dsoundGetCaps(FakeCom* self, void* caps) {
    if (self == nullptr || caps == nullptr) {
        return kDsErrInvalidParam;
    }
    auto* out = static_cast<DWORD*>(caps);
    const DWORD declared = out[0];
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: dsoundGetCaps(%p)\n", caps);
    }
    if (declared < 96u) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    std::memset(caps, 0, 96);
    out[0] = declared;
    out[1] = 0x00000F3Fu; // primary/secondary mono+stereo 8/16 bit, continuous, emulated
    out[2] = 8000;        // dwMinSecondarySampleRate
    out[3] = 96000;       // dwMaxSecondarySampleRate
    out[4] = 1;           // dwPrimaryBuffers
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: dsoundGetCaps size=%u flags=0x%x -> ok\n",
                     declared, out[1]);
    }
    return kDsOk;
}

extern "C" HRESULT WINAPI dsoundDuplicateSoundBuffer(FakeCom* self, void* original, void** out) {
    if (out == nullptr) {
        return kDsErrInvalidParam;
    }
    *out = nullptr;
    if (self == nullptr || original == nullptr) {
        return kDsErrInvalidParam;
    }
    if (self->kind != kKindDirectSound8 && self->kind != kKindDirectSound) {
        return kDsErrInvalidParam;
    }
    auto* source = static_cast<FakeCom*>(original);
    if (source->kind != kKindBuffer || source->isPrimary) {
        return kDsErrInvalidCall;
    }
    std::lock_guard lock(g_dsMu);
    auto* copy = new (std::nothrow) FakeCom();
    if (copy == nullptr) {
        return kDsErrOutOfMemory;
    }
    copy->kind = kKindBuffer;
    copy->vtable = bufferTable();
    copy->flags = source->flags;
    copy->bufferBytes = source->bufferBytes;
    copy->volume = source->volume;
    copy->gainQ15 = source->gainQ15;
    copy->pan = source->pan;
    copy->frequency = source->frequency;
    copy->frequencyCustom = source->frequencyCustom;
    copy->avgBytesPerSec = source->avgBytesPerSec;
    copy->formatTag = source->formatTag;
    copy->numChannels = source->numChannels;
    copy->bitsPerSample = source->bitsPerSample;
    copy->blockAlign = source->blockAlign;
    copy->sampleRate = source->sampleRate;
    try {
        copy->storage = source->storage;
        copy->format = source->format;
    } catch (const std::bad_alloc&) {
        delete copy;
        return kDsErrOutOfMemory;
    }
    copy->device = self;
    ++self->refCount;
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: DuplicateSoundBuffer source=%p copy=%p bytes=%u\n",
                     static_cast<void*>(source), static_cast<void*>(copy), copy->bufferBytes);
    }
    g_buffers.push_back(copy);
    *out = copy;
    return kDsOk;
}
extern "C" HRESULT WINAPI dsoundSetCooperativeLevel(FakeCom* self, void* hwnd, DWORD level) {
    if (self == nullptr ||
        (self->kind != kKindDirectSound8 && self->kind != kKindDirectSound)) {
        return kDsErrInvalidParam;
    }
    if (level < kDsPrioNormal || level > kDsPrioWritePrimary) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    self->prioLevel = level;
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: dsoundSetCooperativeLevel(hwnd=%p level=%u)\n", hwnd, level);
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI dsoundCompact(FakeCom* self) {
    if (self == nullptr ||
        (self->kind != kKindDirectSound8 && self->kind != kKindDirectSound)) {
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    if (self->prioLevel < kDsPrioPriority) {
        return kDsErrPrioLevelNeeded;
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI dsoundGetSpeakerConfig(FakeCom* self, DWORD* config) {
    if (self == nullptr || config == nullptr) {
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: dsoundGetSpeakerConfig invalid\n");
        }
        return kDsErrInvalidParam;
    }
    std::lock_guard lock(g_dsMu);
    *config = self->speakerConfig;
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: dsoundGetSpeakerConfig -> 0x%x\n", *config);
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI dsoundSetSpeakerConfig(FakeCom* self, DWORD config) {
    if (self == nullptr) {
        return kDsErrInvalidParam;
    }
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: dsoundSetSpeakerConfig(0x%x)\n", config);
    }
    return kDsOk;
}
extern "C" HRESULT WINAPI dsoundInitialize(FakeCom* self, const void*) {
    return self != nullptr ? kDsErrAlreadyInitialized : kDsErrInvalidParam;
}
extern "C" HRESULT WINAPI dsoundVerifyCertification(FakeCom* self, DWORD* certified) {
    if (self == nullptr || certified == nullptr) {
        return kDsErrInvalidParam;
    }
    *certified = 1; // DS_UNCERTIFIED
    return kDsOk;
}

// --- vtable construction ---------------------------------------------------------

void** buildTable(int slots, std::uint32_t defaultPop) {
    auto* table = new void*[static_cast<std::size_t>(slots)]();
    for (int i = 0; i < slots; ++i) {
        table[i] = stubReturning(defaultPop);
    }
    table[0] = fnPtr(&fakeQueryInterface);
    table[1] = fnPtr(&fakeAddRef);
    table[2] = fnPtr(&fakeRelease);
    return table;
}

void** directSoundTable() {
    static void** table = [] {
        void** t = buildTable(12, 4); // default: this only
        t[3] = fnPtr(&dsoundCreateSoundBuffer);
        t[4] = fnPtr(&dsoundGetCaps);
        t[5] = fnPtr(&dsoundDuplicateSoundBuffer);
        t[6] = fnPtr(&dsoundSetCooperativeLevel);
        t[7] = fnPtr(&dsoundCompact);
        t[8] = fnPtr(&dsoundGetSpeakerConfig);
        t[9] = fnPtr(&dsoundSetSpeakerConfig);
        t[10] = fnPtr(&dsoundInitialize);
        t[11] = fnPtr(&dsoundVerifyCertification);
        return t;
    }();
    return table;
}

void** directSoundBaseTable() {
    static void** table = [] {
        void** t = buildTable(11, 4); // IDirectSound has no VerifyCertification
        t[3] = fnPtr(&dsoundCreateSoundBuffer);
        t[4] = fnPtr(&dsoundGetCaps);
        t[5] = fnPtr(&dsoundDuplicateSoundBuffer);
        t[6] = fnPtr(&dsoundSetCooperativeLevel);
        t[7] = fnPtr(&dsoundCompact);
        t[8] = fnPtr(&dsoundGetSpeakerConfig);
        t[9] = fnPtr(&dsoundSetSpeakerConfig);
        t[10] = fnPtr(&dsoundInitialize);
        return t;
    }();
    return table;
}

void** bufferTable() {
    static void** table = [] {
        void** t = buildTable(24, 4);
        t[3] = fnPtr(&bufferGetCaps);
        t[4] = fnPtr(&bufferGetCurrentPosition);
        t[5] = fnPtr(&bufferGetFormat);
        t[6] = fnPtr(&bufferGetVolume);
        t[7] = fnPtr(&bufferGetPan);
        t[8] = fnPtr(&bufferGetFrequency);
        t[9] = fnPtr(&bufferGetStatus);
        t[10] = fnPtr(&bufferInitialize);
        t[11] = fnPtr(&bufferLock);
        t[12] = fnPtr(&bufferPlay);
        t[13] = fnPtr(&bufferSetCurrentPosition);
        t[14] = fnPtr(&bufferSetFormat);
        t[15] = fnPtr(&bufferSetVolume);
        t[16] = fnPtr(&bufferSetPan);
        t[17] = fnPtr(&bufferSetFrequency);
        t[18] = fnPtr(&bufferStop);
        t[19] = fnPtr(&bufferUnlock);
        t[20] = fnPtr(&bufferRestore);
        // IDirectSoundBuffer8 additions (21..23) remain simple stubs.
        t[21] = stubReturning(16); // SetFX
        t[22] = stubReturning(16); // AcquireResources
        t[23] = stubReturning(20); // GetObjectInPath
        return t;
    }();
    return table;
}

extern "C" HRESULT WINAPI captureCreateBuffer(FakeCom*, const void*, void**, void*) {
    return kDsErrUnsupported;
}
extern "C" HRESULT WINAPI captureGetCaps(FakeCom*, void*) {
    return kDsErrUnsupported;
}
extern "C" HRESULT WINAPI captureInitialize(FakeCom*, const void*) {
    return kDsErrUnsupported;
}

void** captureTable() {
    static void** table = [] {
        void** t = buildTable(6, 4);
        t[3] = fnPtr(&captureCreateBuffer);
        t[4] = fnPtr(&captureGetCaps);
        t[5] = fnPtr(&captureInitialize);
        return t;
    }();
    return table;
}

void** notifyTable() {
    static void** table = [] {
        void** t = buildTable(4, 4);
        t[3] = fnPtr(&notifySetNotificationPositions);
        return t;
    }();
    return table;
}

FakeCom* makeCom(int kind) {
    auto* obj = new (std::nothrow) FakeCom();
    if (obj == nullptr) {
        return nullptr;
    }
    obj->kind = kind;
    obj->speakerConfig = defaultSpeakerConfig();
    if (kind == kKindBuffer) {
        obj->vtable = bufferTable();
    } else if (kind == kKindNotify) {
        obj->vtable = notifyTable();
    } else if (kind == kKindCapture) {
        obj->vtable = captureTable();
    } else if (kind == kKindDirectSound) {
        obj->vtable = directSoundBaseTable();
    } else {
        obj->vtable = directSoundTable();
    }
    return obj;
}

// --- exported entry points (stdcall) --------------------------------------------

extern "C" HRESULT WINAPI DirectSoundCreate8(const void*, void** out, void* outer) {
    if (out == nullptr) return kDsErrInvalidParam;
    *out = nullptr;
    if (outer != nullptr) return kDsErrInvalidParam;
    FakeCom* obj = makeCom(kKindDirectSound8);
    if (obj == nullptr) return kDsErrOutOfMemory;
    *out = obj;
    return kDsOk;
}
extern "C" HRESULT WINAPI DirectSoundCreate(const void*, void** out, void* outer) {
    if (out == nullptr) return kDsErrInvalidParam;
    *out = nullptr;
    if (outer != nullptr) return kDsErrInvalidParam;
    FakeCom* obj = makeCom(kKindDirectSound);
    if (obj == nullptr) return kDsErrOutOfMemory;
    *out = obj;
    return kDsOk;
}
extern "C" HRESULT WINAPI DirectSoundCaptureCreate8(const void*, void** out, void* outer) {
    if (out == nullptr) return kDsErrInvalidParam;
    *out = nullptr;
    if (outer != nullptr) return kDsErrInvalidParam;
    FakeCom* obj = makeCom(kKindCapture);
    if (obj == nullptr) return kDsErrOutOfMemory;
    *out = obj;
    return kDsOk;
}
extern "C" HRESULT WINAPI DirectSoundCaptureCreate(const void*, void** out, void* outer) {
    return DirectSoundCaptureCreate8(nullptr, out, outer);
}
extern "C" HRESULT WINAPI DirectSoundFullDuplexCreate(const void*, const void*, const void*,
                                                      const void*, void** captureOut, void** renderOut,
                                                      void*) {
    if (captureOut == nullptr || renderOut == nullptr) {
        return kDsErrInvalidParam;
    }
    *captureOut = nullptr;
    *renderOut = nullptr;
    FakeCom* capture = makeCom(kKindCapture);
    FakeCom* render = makeCom(kKindDirectSound8);
    if (capture == nullptr || render == nullptr) {
        if (capture != nullptr) {
            std::lock_guard lock(g_dsMu);
            releaseRefLocked(capture);
        }
        if (render != nullptr) {
            std::lock_guard lock(g_dsMu);
            releaseRefLocked(render);
        }
        return kDsErrOutOfMemory;
    }
    *captureOut = capture;
    *renderOut = render;
    return kDsOk;
}

// DSDEVID_DefaultPlayback / DSDEVID_DefaultCapture / VoicePlayback / VoiceCapture.
constexpr unsigned char kDsDefaultPlaybackGuid[16] = {
    0x00, 0x00, 0xf0, 0xde, 0x6d, 0x9c, 0xed, 0x47,
    0xaa, 0xf1, 0x4d, 0xda, 0x8f, 0x2b, 0x5c, 0x03,
};
constexpr unsigned char kDsDefaultCaptureGuid[16] = {
    0x01, 0x00, 0xf0, 0xde, 0x6d, 0x9c, 0xed, 0x47,
    0xaa, 0xf1, 0x4d, 0xda, 0x8f, 0x2b, 0x5c, 0x03,
};
constexpr unsigned char kDsDefaultVoicePlaybackGuid[16] = {
    0x02, 0x00, 0xf0, 0xde, 0x6d, 0x9c, 0xed, 0x47,
    0xaa, 0xf1, 0x4d, 0xda, 0x8f, 0x2b, 0x5c, 0x03,
};
constexpr unsigned char kDsDefaultVoiceCaptureGuid[16] = {
    0x03, 0x00, 0xf0, 0xde, 0x6d, 0x9c, 0xed, 0x47,
    0xaa, 0xf1, 0x4d, 0xda, 0x8f, 0x2b, 0x5c, 0x03,
};
// Stable synthetic device GUIDs, matching {4C564C50/43-0001-...}.
constexpr unsigned char kPlaybackDeviceGuid[16] = {
    0x50, 0x4c, 0x56, 0x4c, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
};
constexpr unsigned char kCaptureDeviceGuid[16] = {
    0x43, 0x4c, 0x56, 0x4c, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
};

bool guidEquals(const void* guid, const unsigned char (&bytes)[16]) {
    return guid != nullptr && std::memcmp(guid, bytes, 16) == 0;
}

bool callDsEnumCallback(void* callback, const void* guid, const void* description, const void* module,
                        void* refData) {
    const std::uint32_t args[4] = {
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(guid)),
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(description)),
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(module)),
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(refData)),
    };
    return callTitleStdcall(callback, args, 4) != 0;
}

extern "C" HRESULT WINAPI DirectSoundEnumerateA(void* callback, void* refData) {
    if (callback == nullptr) return kDsErrInvalidParam;
    static const char description[] = "Primary Sound Driver";
    static const char module[] = "dsound.dll";
    if (!callDsEnumCallback(callback, nullptr, description, module, refData)) return kDsOk;
    callDsEnumCallback(callback, kPlaybackDeviceGuid, description, module, refData);
    return kDsOk;
}
extern "C" HRESULT WINAPI DirectSoundEnumerateW(void* callback, void* refData) {
    if (callback == nullptr) return kDsErrInvalidParam;
    static const char16_t description[] = u"Primary Sound Driver";
    static const char16_t module[] = u"dsound.dll";
    if (!callDsEnumCallback(callback, nullptr, description, module, refData)) return kDsOk;
    callDsEnumCallback(callback, kPlaybackDeviceGuid, description, module, refData);
    return kDsOk;
}
extern "C" HRESULT WINAPI DirectSoundCaptureEnumerateA(void* callback, void* refData) {
    if (callback == nullptr) return kDsErrInvalidParam;
    static const char description[] = "Primary Sound Capture Driver";
    static const char module[] = "dsound.dll";
    if (!callDsEnumCallback(callback, nullptr, description, module, refData)) return kDsOk;
    callDsEnumCallback(callback, kCaptureDeviceGuid, description, module, refData);
    return kDsOk;
}
extern "C" HRESULT WINAPI DirectSoundCaptureEnumerateW(void* callback, void* refData) {
    if (callback == nullptr) return kDsErrInvalidParam;
    static const char16_t description[] = u"Primary Sound Capture Driver";
    static const char16_t module[] = u"dsound.dll";
    if (!callDsEnumCallback(callback, nullptr, description, module, refData)) return kDsOk;
    callDsEnumCallback(callback, kCaptureDeviceGuid, description, module, refData);
    return kDsOk;
}

extern "C" HRESULT WINAPI GetDeviceID(const void* sourceGuid, void* deviceId) {
    if (deviceId == nullptr) return kDsErrInvalidParam;
    if (sourceGuid == nullptr ||
        guidEquals(sourceGuid, kDsDefaultPlaybackGuid) ||
        guidEquals(sourceGuid, kDsDefaultVoicePlaybackGuid)) {
        std::memcpy(deviceId, kPlaybackDeviceGuid, 16);
        return kDsOk;
    }
    if (guidEquals(sourceGuid, kDsDefaultCaptureGuid) ||
        guidEquals(sourceGuid, kDsDefaultVoiceCaptureGuid)) {
        std::memcpy(deviceId, kCaptureDeviceGuid, 16);
        return kDsOk;
    }
    if (guidEquals(sourceGuid, kPlaybackDeviceGuid) ||
        guidEquals(sourceGuid, kCaptureDeviceGuid)) {
        std::memcpy(deviceId, sourceGuid, 16);
        return kDsOk;
    }
    return kDsErrInvalidParam;
}

} // namespace

void* resolveDsound(const ImportFunction& function) {
    const std::unordered_map<std::string, void*> byName = {
        {"DirectSoundCreate", fnPtr(&DirectSoundCreate)},
        {"DirectSoundCreate8", fnPtr(&DirectSoundCreate8)},
        {"DirectSoundCaptureCreate", fnPtr(&DirectSoundCaptureCreate)},
        {"DirectSoundCaptureCreate8", fnPtr(&DirectSoundCaptureCreate8)},
        {"DirectSoundEnumerateA", fnPtr(&DirectSoundEnumerateA)},
        {"DirectSoundEnumerateW", fnPtr(&DirectSoundEnumerateW)},
        {"DirectSoundCaptureEnumerateA", fnPtr(&DirectSoundCaptureEnumerateA)},
        {"DirectSoundCaptureEnumerateW", fnPtr(&DirectSoundCaptureEnumerateW)},
        {"DirectSoundFullDuplexCreate", fnPtr(&DirectSoundFullDuplexCreate)},
        {"GetDeviceID", fnPtr(&GetDeviceID)},
    };
    if (function.name) {
        if (auto it = byName.find(*function.name); it != byName.end()) {
            return it->second;
        }
        return nullptr;
    }
    if (!function.ordinal) {
        return nullptr;
    }
    static const std::unordered_map<std::uint16_t, const char*> byOrdinal = {
        {1, "DirectSoundCreate"}, {2, "DirectSoundEnumerateA"}, {3, "DirectSoundEnumerateW"},
        {6, "DirectSoundCaptureCreate"}, {7, "DirectSoundCaptureEnumerateA"},
        {8, "DirectSoundCaptureEnumerateW"}, {9, "GetDeviceID"}, {10, "DirectSoundFullDuplexCreate"},
        {11, "DirectSoundCreate8"}, {12, "DirectSoundCaptureCreate8"},
    };
    if (auto it = byOrdinal.find(*function.ordinal); it != byOrdinal.end()) {
        return byName.at(it->second);
    }
    return nullptr;
}

} // namespace linvx::win32
