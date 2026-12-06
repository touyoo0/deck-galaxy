#include "savestate.h"

#include "overlay/overlay_manager.h"
#include "ps2_runtime.h"
#include "Stubs/CD.h"
#include "draw_state_mirror.h"
#include "native_producer.h"
#include "scene_timing.h"
#include "text_language.h"
#include "ui/ui_text.h"
#include "Stubs/Pad.h"
#include "runtime/ee_scheduler.h"
#include "vif1_thread.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include <condition_variable>
#include <ctime>
#include <dlfcn.h>
#include <sys/stat.h>

namespace rg::savestate
{
namespace
{
using ps2_savestate::Reader;
using ps2_savestate::SaveStateError;
using ps2_savestate::Writer;

constexpr uint32_t kMagic = ps2_savestate::makeTag('R', 'G', 'S', 'S');
// Bumped with any change to what the files hold.
constexpr uint32_t kVersion = 2u;
constexpr auto kGiveUpAfter = std::chrono::seconds(5);
constexpr int kNoSlot = -1;

// Auto-save settings and timer state.
std::atomic<bool> g_autoSaveEnabled{true};
std::atomic<int> g_autoSaveIntervalMinutes{2};
std::atomic<int> g_autoSaveNotify{static_cast<int>(AutoSaveNotify::Text)};
std::atomic<bool> g_autoSaveInFlight{false};
std::atomic<bool> g_autoResetRequested{true};
std::chrono::steady_clock::time_point g_autoLastTick{};
double g_autoElapsedSeconds = 0.0;

std::mutex g_messageMutex;
// A message is an English format with at most one %s and its argument; it is
// translated when the menu takes it (takeNotification), on the menu's thread.
struct Message
{
    std::string format;
    std::string arg;
    bool iconOnly = false;
    bool autoSave = false;
};
std::deque<Message> g_messages;

void say(const std::string &format, const std::string &arg = {}, bool player = true)
{
    std::string text = format;
    if (const size_t at = text.find("%s"); at != std::string::npos)
        text.replace(at, 2, arg);
    std::fprintf(stderr, "[savestate] %s\n", text.c_str());
    if (player)
    {
        std::lock_guard lock(g_messageMutex);
        g_messages.push_back({format, arg, false, false});
    }
}

void notifyAutoSave()
{
    const auto mode = static_cast<AutoSaveNotify>(g_autoSaveNotify.load(std::memory_order_relaxed));
    if (mode == AutoSaveNotify::None)
        return;
    std::lock_guard lock(g_messageMutex);
    if (mode == AutoSaveNotify::Icon)
        g_messages.push_back({{}, {}, true, true});
    else
        g_messages.push_back({"Auto-saved", {}, false, true});
}

// The settings folder: the one RG_SETTINGS_FILE is in, else the usual one.
std::filesystem::path stateDir()
{
    std::filesystem::path base;
    if (const char *file = std::getenv("RG_SETTINGS_FILE"); file && *file)
    {
        base = std::filesystem::path(file).parent_path();
    }
    else
    {
        const char *home = std::getenv("HOME");
        base = std::filesystem::path(home && *home ? home : ".") / ".local" / "share" / "RogueGalaxy";
    }
    return base / "states";
}

std::filesystem::path slotPath(int slot)
{
    if (slot == kAutoSaveSlot)
        return stateDir() / "autosave.rgs";
    return stateDir() / ("slot" + std::to_string(slot) + ".rgs");
}

// A state is only good for the build that took it: it holds the machine under
// that build's code, and a newer one (an update) would run it under other code.
// Its build is kept beside it, `slotN.rev` (or `autosave.rev`); Continue offers
// only a state of this build. The player's slots are left to him: loading one
// by hand still loads it.
std::filesystem::path slotRevisionPath(int slot)
{
    if (slot == kAutoSaveSlot)
        return stateDir() / "autosave.rev";
    return stateDir() / ("slot" + std::to_string(slot) + ".rev");
}

void writeSlotRevision(int slot)
{
    std::ofstream file(slotRevisionPath(slot), std::ios::trunc);
    file << RG_REVISION << '\n';
}

bool slotFits(int slot)
{
    std::ifstream file(slotRevisionPath(slot));
    std::string revision;
    std::getline(file, revision);
    return file && revision == RG_REVISION;
}

// The slot Continue loads: the one saved last, of this build (including the
// auto-save slot). kNoSlot: none.
int latestSlot()
{
    int best = kNoSlot;
    time_t bestTime = 0;
    for (int slot = kAutoSaveSlot; slot <= kSlots; ++slot)
    {
        struct stat info{};
        if (::stat(slotPath(slot).c_str(), &info) != 0 || info.st_size <= 0 || !slotFits(slot))
            continue;
        if (best == kNoSlot || info.st_mtime >= bestTime)
        {
            best = slot;
            bestTime = info.st_mtime;
        }
    }
    return best;
}

bool validManualSlot(int slot)
{
    return slot >= 1 && slot <= kSlots;
}

bool validAnySlot(int slot)
{
    return slot == kAutoSaveSlot || validManualSlot(slot);
}

// The file starts with the magic, the version, the size of the RAM and the
// name of the overlay that was resident: the function table the hooks patch
// follows the overlay, so loading one makes the overlay it was saved under the
// resident one first (checkHeader tells which).
void writeHeader(Writer &out)
{
    out.put<uint32_t>(kMagic);
    out.put<uint32_t>(kVersion);
    out.put<uint32_t>(PS2_RAM_SIZE);
    const char *overlay = rg::overlay::residentName();
    const std::string name = overlay ? overlay : "";
    out.put<uint32_t>(static_cast<uint32_t>(name.size()));
    out.bytes(name.data(), name.size());
}

// Returns an empty string when the header fits this process, else why not;
// `overlay` is the one the state was saved under.
std::string checkHeader(Reader &in, std::string &overlay)
{
    if (in.get<uint32_t>() != kMagic)
        return "not a save state";
    if (in.get<uint32_t>() != kVersion)
        return "a save state of another version";
    if (in.get<uint32_t>() != PS2_RAM_SIZE)
        return "a save state of another memory size";
    const uint32_t length = in.get<uint32_t>();
    if (length > 256u)
        return "a damaged save state";
    std::string name(length, '\0');
    in.bytes(name.data(), length);
    overlay = name;
    return {};
}

// ---- the pad ports: which are open, in which mode. The runtime keeps that on the
// host side, outside the machine a state holds, so a state loaded by a process
// whose game has not opened a port yet (Continue, from the home screen) would
// have the game read "controller not connected". The ports' settings follow the
// machine as a trailer: a file without one (an older state) loads as before.
constexpr uint32_t kPadTag = 0x31444150u; // "PAD1"

void writePadTrailer(Writer &out)
{
    const ps2_stubs::PadDebugSnapshot snapshot = ps2_stubs::getPadDebugSnapshot();
    out.put<uint32_t>(kPadTag);
    for (size_t port = 0; port < ps2_stubs::kPadDebugPortCount; ++port)
    {
        const ps2_stubs::PadDebugPortSnapshot &p = snapshot.ports[port][0];
        out.put<uint8_t>(p.open ? 1u : 0u);
        out.put<uint8_t>(p.analogMode ? 1u : 0u);
        out.put<uint8_t>(p.pressureEnabled ? 1u : 0u);
        out.put<uint16_t>(p.buttonMask);
        out.put<uint32_t>(p.dmaAddr);
    }
}

// Opens the ports as the state's game had them, through the same calls the game
// makes: the buffer scePadPortOpen clears is put back as it was.
void readPadTrailer(Reader &in, PS2Runtime &runtime)
{
    if (in.remaining() < sizeof(uint32_t) || in.get<uint32_t>() != kPadTag)
        return;
    uint8_t *rdram = runtime.memory().getRDRAM();
    for (size_t port = 0; port < ps2_stubs::kPadDebugPortCount; ++port)
    {
        const bool open = in.get<uint8_t>() != 0u;
        const bool analog = in.get<uint8_t>() != 0u;
        const bool pressure = in.get<uint8_t>() != 0u;
        const uint16_t mask = in.get<uint16_t>();
        const uint32_t dma = in.get<uint32_t>();
        if (!open || dma == 0u || dma + 32u > PS2_RAM_SIZE)
            continue;
        R5900Context ctx{};
        const auto set = [&ctx](int reg, uint32_t value) { ctx.r[reg] = _mm_set_epi64x(0, value); };
        uint8_t buffer[32];
        std::memcpy(buffer, rdram + dma, sizeof(buffer));
        set(4, static_cast<uint32_t>(port));
        set(5, 0u);
        set(6, dma);
        ps2_stubs::scePadPortOpen(rdram, &ctx, &runtime);
        std::memcpy(rdram + dma, buffer, sizeof(buffer));
        if (analog)
        {
            set(6, 1u);
            ps2_stubs::scePadSetMainMode(rdram, &ctx, &runtime);
        }
        if (pressure)
            ps2_stubs::scePadEnterPressMode(rdram, &ctx, &runtime);
        set(6, mask);
        ps2_stubs::scePadSetButtonInfo(rdram, &ctx, &runtime);
    }
}

// ---- thumbnails: a small picture of the game at the moment of a save, beside
// the slot as "slotN.<time>.thumb.bmp". The picture is the presenter's, the
// state the executor's, and either may come first: whichever arrives second
// writes the file. The name changes with each picture: the menu's texture
// cache keeps a file's pixels for as long as the process runs.
constexpr uint32_t kThumbnailWidth = 192;

struct Thumbnail
{
    std::vector<uint8_t> rgb; // top row first
    uint32_t width = 0, height = 0;
};
std::mutex g_thumbMutex;
Thumbnail g_thumbPending[kSlots + 1];
bool g_thumbAwaiting[kSlots + 1] = {};

std::string thumbnailPrefix(int slot)
{
    if (slot == kAutoSaveSlot)
        return "autosave.";
    return "slot" + std::to_string(slot) + ".";
}

bool isThumbnailOf(const std::filesystem::path &path, int slot)
{
    const std::string name = path.filename().string();
    return name.rfind(thumbnailPrefix(slot), 0) == 0 && name.size() > 10 &&
           name.compare(name.size() - 10, 10, ".thumb.bmp") == 0;
}

void removeThumbnails(int slot)
{
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(stateDir(), ec))
        if (isThumbnailOf(entry.path(), slot))
            std::filesystem::remove(entry.path(), ec);
}

// A 24-bit BMP, which the menu's picture loader reads.
void writeBmp(const std::filesystem::path &path, const Thumbnail &picture)
{
    const uint32_t rowBytes = (picture.width * 3u + 3u) & ~3u;
    const uint32_t imageBytes = rowBytes * picture.height;
    std::vector<uint8_t> file(54u + imageBytes, 0u);
    const auto put32 = [&](size_t at, uint32_t value) { std::memcpy(&file[at], &value, 4); };
    file[0] = 'B';
    file[1] = 'M';
    put32(2, static_cast<uint32_t>(file.size()));
    put32(10, 54u);
    put32(14, 40u);
    put32(18, picture.width);
    put32(22, picture.height); // positive: rows bottom first
    const uint16_t planes = 1, bits = 24;
    std::memcpy(&file[26], &planes, 2);
    std::memcpy(&file[28], &bits, 2);
    put32(34, imageBytes);
    for (uint32_t y = 0; y < picture.height; ++y)
    {
        uint8_t *row = &file[54u + (picture.height - 1u - y) * rowBytes];
        const uint8_t *source = &picture.rgb[static_cast<size_t>(y) * picture.width * 3u];
        for (uint32_t x = 0; x < picture.width; ++x)
        {
            row[x * 3u + 0] = source[x * 3u + 2];
            row[x * 3u + 1] = source[x * 3u + 1];
            row[x * 3u + 2] = source[x * 3u + 0];
        }
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(file.data()), static_cast<std::streamsize>(file.size()));
}

// With g_thumbMutex held.
void writeThumbnailLocked(int slot)
{
    std::error_code ec;
    std::filesystem::create_directories(stateDir(), ec);
    removeThumbnails(slot);
    writeBmp(stateDir() / (thumbnailPrefix(slot) + std::to_string(static_cast<long long>(std::time(nullptr))) + "." +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 100000) +
                           ".thumb.bmp"),
             g_thumbPending[slot]);
    g_thumbPending[slot] = {};
    g_thumbAwaiting[slot] = false;
}

// The state of `slot` is on disk: its picture goes with it, now or when it
// arrives. One that never comes leaves no picture rather than the old state's.
void thumbnailSaved(int slot)
{
    std::lock_guard lock(g_thumbMutex);
    if (!g_thumbPending[slot].rgb.empty())
    {
        writeThumbnailLocked(slot);
        return;
    }
    removeThumbnails(slot);
    g_thumbAwaiting[slot] = true;
}

// ---- the file: a small header, then the stream, zstd-compressed when the
// library is there. libzstd is loaded when first needed rather than linked: the
// build container has no development files for it, and the stream is the same
// without it, only four times larger (a slot is 42 MB raw, 11 MB compressed,
// in 0.05 s and 0.04 s).
constexpr uint32_t kFileMagic = ps2_savestate::makeTag('R', 'G', 'S', 'F');
enum Codec : uint32_t
{
    kRaw = 0,
    kZstd = 1,
};
struct FileHeader
{
    uint32_t magic = kFileMagic;
    uint32_t codec = kRaw;
    uint64_t rawSize = 0;
};
constexpr int kZstdLevel = 3;

struct Zstd
{
    size_t (*compressBound)(size_t) = nullptr;
    size_t (*compress)(void *, size_t, const void *, size_t, int) = nullptr;
    size_t (*decompress)(void *, size_t, const void *, size_t) = nullptr;
    unsigned (*isError)(size_t) = nullptr;
};

const Zstd *zstd()
{
    static const Zstd *library = []() -> const Zstd *
    {
        void *handle = dlopen("libzstd.so.1", RTLD_NOW);
        if (!handle)
            return nullptr;
        static Zstd functions;
        functions.compressBound = reinterpret_cast<decltype(functions.compressBound)>(dlsym(handle, "ZSTD_compressBound"));
        functions.compress = reinterpret_cast<decltype(functions.compress)>(dlsym(handle, "ZSTD_compress"));
        functions.decompress = reinterpret_cast<decltype(functions.decompress)>(dlsym(handle, "ZSTD_decompress"));
        functions.isError = reinterpret_cast<decltype(functions.isError)>(dlsym(handle, "ZSTD_isError"));
        if (!functions.compressBound || !functions.compress || !functions.decompress || !functions.isError)
            return nullptr;
        return &functions;
    }();
    return library;
}

// The file's bytes for a stream: header and payload.
std::vector<uint8_t> encodeFile(const std::vector<uint8_t> &raw)
{
    FileHeader header;
    header.rawSize = raw.size();
    std::vector<uint8_t> file;
    if (const Zstd *z = zstd())
    {
        const size_t bound = z->compressBound(raw.size());
        file.resize(sizeof(FileHeader) + bound);
        const size_t packed = z->compress(file.data() + sizeof(FileHeader), bound, raw.data(), raw.size(), kZstdLevel);
        if (!z->isError(packed))
        {
            header.codec = kZstd;
            file.resize(sizeof(FileHeader) + packed);
            std::memcpy(file.data(), &header, sizeof(header));
            return file;
        }
    }
    file.resize(sizeof(FileHeader) + raw.size());
    std::memcpy(file.data(), &header, sizeof(header));
    std::memcpy(file.data() + sizeof(FileHeader), raw.data(), raw.size());
    return file;
}

// The stream in a file's bytes; empty, with the reason, when it cannot be had.
// A file without the header is a stream as the first build wrote it.
std::vector<uint8_t> decodeFile(std::vector<uint8_t> file, std::string &why)
{
    uint32_t magic = 0;
    if (file.size() >= sizeof(magic))
        std::memcpy(&magic, file.data(), sizeof(magic));
    if (magic != kFileMagic)
        return file;
    FileHeader header;
    if (file.size() < sizeof(header))
    {
        why = "a damaged save state";
        return {};
    }
    std::memcpy(&header, file.data(), sizeof(header));
    const uint8_t *payload = file.data() + sizeof(header);
    const size_t payloadSize = file.size() - sizeof(header);
    if (header.rawSize > (256ull << 20))
    {
        why = "a damaged save state";
        return {};
    }
    if (header.codec == kRaw)
    {
        if (payloadSize != header.rawSize)
        {
            why = "a damaged save state";
            return {};
        }
        return std::vector<uint8_t>(payload, payload + payloadSize);
    }
    const Zstd *z = header.codec == kZstd ? zstd() : nullptr;
    if (!z)
    {
        why = "this save state needs libzstd, which is not on this system";
        return {};
    }
    std::vector<uint8_t> raw(static_cast<size_t>(header.rawSize));
    const size_t got = z->decompress(raw.data(), raw.size(), payload, payloadSize);
    if (z->isError(got) || got != raw.size())
    {
        why = "a damaged save state";
        return {};
    }
    return raw;
}

// A file being written, per slot: a load waits for it. And a count, so the
// game does not end with one half done (flush()).
std::mutex g_slotLock[kSlots + 1];
std::mutex g_writerMutex;
std::condition_variable g_writerDone;
int g_writers = 0;

struct Pending
{
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    std::string lastReason;
    // Set once the request is over, the file's writing started or the try
    // given up.
    std::atomic<bool> finished{false};
    std::atomic<bool> saved{false};
};

void doSave(PS2Runtime &runtime, int slot, std::shared_ptr<Pending> pending, bool &done, bool isAuto)
{
    // The lists the game started are still running on the VIF1 thread; wait
    // for them so the memory and the registers belong to one moment.
    rg::vif1::drainForSnapshot();

    Writer out;
    writeHeader(out);
    std::string why;
    const bool taken = runtime.eeScheduler().saveMachine(out, why);
    if (taken)
    {
        writePadTrailer(out);
        ps2_stubs::cdSaveState(out, &runtime);
        rg::nativeproducer::saveState(out);
        rg::drawstate::saveState(out);
        rg::timing::saveState(out);
        rg::nativeproducer::saveFills(out);
        rg::nativeproducer::saveProduced(out);
    }
    if (!taken)
    {
        pending->lastReason = why;
        if (std::chrono::steady_clock::now() - pending->since < kGiveUpAfter)
        {
            done = false;
            return;
        }
        if (isAuto)
        {
            std::fprintf(stderr, "[savestate] auto-save skipped: %s\n", why.c_str());
            g_autoSaveInFlight.store(false, std::memory_order_relaxed);
        }
        else
        {
            say("Could not save: %s", why);
        }
        done = true;
        return;
    }

    // Compressing and writing take longer than a frame: off the game's thread,
    // the stream handed over. The slot's old file stays until the new one is
    // whole.
    {
        std::lock_guard lock(g_writerMutex);
        ++g_writers;
    }
    std::thread(
        [slot, isAuto, since = pending->since, raw = std::move(out.buffer())]
        {
            std::lock_guard slotLock(g_slotLock[slot]);
            const std::vector<uint8_t> file = encodeFile(raw);
            std::error_code ec;
            std::filesystem::create_directories(stateDir(), ec);
            const std::filesystem::path path = slotPath(slot);
            const std::filesystem::path temp = path.string() + ".tmp";
            bool ok = false;
            {
                std::ofstream out(temp, std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char *>(file.data()), static_cast<std::streamsize>(file.size()));
                ok = static_cast<bool>(out);
            }
            if (ok)
            {
                std::filesystem::rename(temp, path, ec);
                ok = !ec;
            }
            if (ok)
            {
                if (isAuto)
                {
                    std::fprintf(stderr, "[savestate] auto-save: %zu bytes (%zu on disk), after %.2f s\n", raw.size(),
                                 file.size(),
                                 std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count());
                    writeSlotRevision(slot);
                    notifyAutoSave();
                }
                else
                {
                    std::fprintf(stderr, "[savestate] slot %d: %zu bytes (%zu on disk), after %.2f s\n", slot,
                                 raw.size(), file.size(),
                                 std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count());
                    writeSlotRevision(slot);
                    say("Saved to slot %s", std::to_string(slot));
                }
                thumbnailSaved(slot);
            }
            else if (isAuto)
            {
                std::fprintf(stderr, "[savestate] auto-save: could not write file\n");
            }
            else
            {
                say("Could not write the save state");
            }
            if (isAuto)
                g_autoSaveInFlight.store(false, std::memory_order_relaxed);
            std::lock_guard lock(g_writerMutex);
            --g_writers;
            g_writerDone.notify_all();
        })
        .detach();
    pending->saved = true;
    done = true;
}

// Continue's load waits for the boot (requestAutoLoad) up to this long, and
// the vblanks the guest runs first (1.5 s).
constexpr auto kBootWait = std::chrono::seconds(20);
constexpr uint64_t kBootTicks = 90;
// The slot Continue is loading (kNoSlot: none), and until when its load may be
// asked again.
int g_continueSlot = kNoSlot;
std::chrono::steady_clock::time_point g_autoLoadDeadline{};

void doLoad(PS2Runtime &runtime, int slot, bool &done)
{
    done = true;
    std::vector<uint8_t> bytes;
    {
        // A save still being written to this slot is waited for.
        std::lock_guard slotLock(g_slotLock[slot]);
        std::ifstream file(slotPath(slot), std::ios::binary | std::ios::ate);
        if (!file)
        {
            if (slot == kAutoSaveSlot)
                say("Auto-save slot is empty");
            else
                say("Slot %s is empty", std::to_string(slot));
            return;
        }
        const std::streamsize size = file.tellg();
        file.seekg(0);
        std::vector<uint8_t> packed(static_cast<size_t>(size));
        if (!file.read(reinterpret_cast<char *>(packed.data()), size))
        {
            say("Could not read the save state");
            return;
        }
        std::string why;
        bytes = decodeFile(std::move(packed), why);
        if (bytes.empty())
        {
            say("Could not load: %s", why);
            return;
        }
    }

    rg::vif1::drainForSnapshot();
    try
    {
        Reader in(bytes.data(), bytes.size());
        std::string overlay;
        const std::string problem = checkHeader(in, overlay);
        if (!problem.empty())
        {
            say("Could not load: %s", problem);
            return;
        }
        const std::string before = rg::overlay::residentName();
        if (overlay != before && !rg::overlay::makeResident(overlay.c_str()))
        {
            say("Could not load: saved in an area this build does not have (%s)", overlay);
            return;
        }
        try
        {
            runtime.eeScheduler().loadMachine(in);
            rg::textlanguage::forgetGuestMemory();
            readPadTrailer(in, runtime);
            // The disc's files and stream (a state from before has none).
            if (in.remaining() >= sizeof(uint32_t))
            {
                ps2_stubs::cdLoadState(in, &runtime);
                // The renderer's side of the picture (a state from before has none).
                if (in.remaining() >= sizeof(uint32_t))
                {
                    rg::nativeproducer::loadState(in);
                    rg::drawstate::loadState(in);
                    if (in.remaining() >= sizeof(uint32_t))
                    {
                        rg::timing::loadState(in);
                        if (in.remaining() >= sizeof(uint32_t))
                        {
                            rg::nativeproducer::loadFills(in);
                            // The uploads not yet taken (a state from before has none).
                            if (in.remaining() >= sizeof(uint32_t))
                                rg::nativeproducer::loadProduced(in);
                        }
                    }
                }
            }
        }
        catch (...)
        {
            // The machine is as it was: so is the code that goes with it.
            rg::overlay::makeResident(before.c_str());
            throw;
        }
    }
    catch (const SaveStateError &error)
    {
        // The scheduler's part is read before anything changes, the memory's
        // is not: a failure here may have left the machine half loaded.
        // Continue loads while the game boots, which plays its logos as movies:
        // the load asks again until the movie ends (it refused before it
        // touched anything).
        if (slot == g_continueSlot && std::strstr(error.what(), "movie") &&
            std::chrono::steady_clock::now() < g_autoLoadDeadline)
        {
            done = false;
            return;
        }
        say("Load failed: %s", error.what());
        return;
    }
    resetAutoSaveTimer();
    if (slot != g_continueSlot)
    {
        if (slot == kAutoSaveSlot)
            say("Loaded auto-save");
        else
            say("Loaded slot %s", std::to_string(slot));
    }
}

SlotInfo readSlotInfo(int slot, bool includePicture)
{
    SlotInfo entry;
    struct stat info{};
    if (::stat(slotPath(slot).c_str(), &info) != 0 || info.st_size <= 0)
        return entry;
    entry.used = true;
    std::tm local{};
    const time_t when = info.st_mtime;
    localtime_r(&when, &local);
    char text[32];
    std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M", &local);
    entry.when = text;
    if (includePicture)
    {
        std::error_code ec;
        for (const auto &file : std::filesystem::directory_iterator(stateDir(), ec))
            if (isThumbnailOf(file.path(), slot))
                entry.picture = file.path().string();
    }
    return entry;
}

} // namespace

void setAutoSaveEnabled(bool on)
{
    const bool was = g_autoSaveEnabled.exchange(on, std::memory_order_relaxed);
    if (was != on)
        resetAutoSaveTimer();
}

bool autoSaveEnabled()
{
    return g_autoSaveEnabled.load(std::memory_order_relaxed);
}

void setAutoSaveIntervalMinutes(int minutes)
{
    g_autoSaveIntervalMinutes.store(std::clamp(minutes, 1, 30), std::memory_order_relaxed);
}

int autoSaveIntervalMinutes()
{
    return g_autoSaveIntervalMinutes.load(std::memory_order_relaxed);
}

void setAutoSaveNotify(AutoSaveNotify mode)
{
    const int value = std::clamp(static_cast<int>(mode), 0, 2);
    g_autoSaveNotify.store(value, std::memory_order_relaxed);
}

AutoSaveNotify autoSaveNotify()
{
    return static_cast<AutoSaveNotify>(g_autoSaveNotify.load(std::memory_order_relaxed));
}

void resetAutoSaveTimer()
{
    g_autoResetRequested.store(true, std::memory_order_relaxed);
}

bool tickAutoSave(bool playing)
{
    const auto now = std::chrono::steady_clock::now();
    if (g_autoResetRequested.exchange(false, std::memory_order_relaxed) ||
        g_autoLastTick == std::chrono::steady_clock::time_point{})
    {
        g_autoElapsedSeconds = 0.0;
        g_autoLastTick = now;
    }
    if (!g_autoSaveEnabled.load(std::memory_order_relaxed))
    {
        g_autoElapsedSeconds = 0.0;
        g_autoLastTick = now;
        return false;
    }
    if (!playing || g_autoSaveInFlight.load(std::memory_order_relaxed) ||
        !ps2_stubs::getPadDebugSnapshot().ports[0][0].open)
    {
        g_autoLastTick = now;
        return false;
    }
    const double dt = std::clamp(std::chrono::duration<double>(now - g_autoLastTick).count(), 0.0, 1.0);
    g_autoLastTick = now;
    g_autoElapsedSeconds += dt;
    const double intervalSeconds =
        static_cast<double>(std::clamp(g_autoSaveIntervalMinutes.load(std::memory_order_relaxed), 1, 30)) * 60.0;
    if (g_autoElapsedSeconds >= intervalSeconds)
    {
        g_autoElapsedSeconds = 0.0;
        return true;
    }
    return false;
}

void requestSave(PS2Runtime &runtime, int slot)
{
    if (!validManualSlot(slot))
        return;
    {
        // A picture left from an earlier request is not this save's.
        std::lock_guard lock(g_thumbMutex);
        g_thumbPending[slot] = {};
        g_thumbAwaiting[slot] = false;
    }
    auto pending = std::make_shared<Pending>();
    runtime.eeScheduler().requestExecutorTask(
        [&runtime, slot, pending]
        {
            bool done = true;
            doSave(runtime, slot, pending, done, false);
            return done;
        });
}

void requestAutoSave(PS2Runtime &runtime)
{
    if (g_autoSaveInFlight.exchange(true, std::memory_order_relaxed))
        return;
    {
        std::lock_guard lock(g_thumbMutex);
        g_thumbPending[kAutoSaveSlot] = {};
        g_thumbAwaiting[kAutoSaveSlot] = false;
    }
    auto pending = std::make_shared<Pending>();
    runtime.eeScheduler().requestExecutorTask(
        [&runtime, pending]
        {
            bool done = true;
            doSave(runtime, kAutoSaveSlot, pending, done, true);
            return done;
        });
}

void requestLoad(PS2Runtime &runtime, int slot)
{
    if (!validAnySlot(slot))
        return;
    resetAutoSaveTimer();
    runtime.eeScheduler().requestExecutorTask(
        [&runtime, slot]
        {
            bool done = true;
            doLoad(runtime, slot, done);
            return done;
        });
}

void requestAutoLoad(PS2Runtime &runtime)
{
    // Continue is pressed on the home screen, with the guest not yet run: the
    // host's side of the boot (the sound driver on the IOP and its audio
    // stream, the RPC tables, the game's pad ports) does not exist, and a
    // state cannot bring it (it is not in it). The game boots first, as for
    // Play, and the state loads once it has opened its pad: no sound and
    // broken textures otherwise.
    const int slot = latestSlot();
    if (slot == kNoSlot)
        return;
    resetAutoSaveTimer();
    const auto started = std::chrono::steady_clock::now();
    g_continueSlot = slot;
    g_autoLoadDeadline = started + kBootWait;
    const uint64_t firstTick = runtime.eeScheduler().currentVSyncTick();
    auto lastTry = std::make_shared<std::chrono::steady_clock::time_point>();
    runtime.eeScheduler().requestExecutorTask(
        [&runtime, slot, started, firstTick, lastTry]
        {
            const auto now = std::chrono::steady_clock::now();
            const bool booted = runtime.eeScheduler().currentVSyncTick() >= firstTick + kBootTicks &&
                                ps2_stubs::getPadDebugSnapshot().ports[0][0].open;
            if (!booted && now - started < kBootWait)
                return false;
            // A refused load asks again; not every pass.
            if (*lastTry != std::chrono::steady_clock::time_point{} && now - *lastTry < std::chrono::milliseconds(200))
                return false;
            *lastTry = now;
            bool done = true;
            doLoad(runtime, slot, done);
            if (done)
                g_continueSlot = kNoSlot;
            return done;
        });
}

SlotInfo autoSlot()
{
    // The states the first Continue kept by itself are no longer used.
    static const bool cleaned = [] {
        std::error_code ec;
        std::filesystem::remove(stateDir() / "auto.rgs", ec);
        std::filesystem::remove(stateDir() / "auto.rev", ec);
        return true;
    }();
    (void)cleaned;
    const int slot = latestSlot();
    if (slot == kNoSlot)
        return {};
    return readSlotInfo(slot, false);
}

SlotInfo autoSaveSlot()
{
    return readSlotInfo(kAutoSaveSlot, true);
}

bool takeNotification(Notification &out)
{
    std::lock_guard lock(g_messageMutex);
    if (g_messages.empty())
        return false;
    const Message message = std::move(g_messages.front());
    g_messages.pop_front();
    out.iconOnly = message.iconOnly;
    out.autoSave = message.autoSave;
    if (message.iconOnly)
    {
        out.text.clear();
        return true;
    }
    out.text = dq8::ui::L(message.format);
    if (const size_t at = out.text.find("%s"); at != std::string::npos)
        out.text.replace(at, 2, dq8::ui::L(message.arg));
    return true;
}

void offerThumbnail(int slot, const uint8_t *rgba, uint32_t width, uint32_t height)
{
    if (!validAnySlot(slot) || !rgba || width == 0u || height == 0u)
        return;
    // A box filter down to kThumbnailWidth, the picture's own shape.
    Thumbnail small;
    small.width = std::min(kThumbnailWidth, width);
    small.height = std::max(1u, static_cast<uint32_t>(static_cast<uint64_t>(small.width) * height / width));
    small.rgb.resize(static_cast<size_t>(small.width) * small.height * 3u);
    for (uint32_t y = 0; y < small.height; ++y)
    {
        const uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(y) * height / small.height);
        const uint32_t y1 = std::max(y0 + 1u, static_cast<uint32_t>(static_cast<uint64_t>(y + 1u) * height / small.height));
        for (uint32_t x = 0; x < small.width; ++x)
        {
            const uint32_t x0 = static_cast<uint32_t>(static_cast<uint64_t>(x) * width / small.width);
            const uint32_t x1 = std::max(x0 + 1u, static_cast<uint32_t>(static_cast<uint64_t>(x + 1u) * width / small.width));
            uint32_t sum[3] = {0, 0, 0}, count = 0;
            for (uint32_t sy = y0; sy < y1; ++sy)
                for (uint32_t sx = x0; sx < x1; ++sx)
                {
                    const uint8_t *pixel = rgba + (static_cast<size_t>(sy) * width + sx) * 4u;
                    sum[0] += pixel[0];
                    sum[1] += pixel[1];
                    sum[2] += pixel[2];
                    ++count;
                }
            uint8_t *out = &small.rgb[(static_cast<size_t>(y) * small.width + x) * 3u];
            for (int c = 0; c < 3; ++c)
                out[c] = static_cast<uint8_t>(sum[c] / count);
        }
    }
    std::lock_guard lock(g_thumbMutex);
    g_thumbPending[slot] = std::move(small);
    if (g_thumbAwaiting[slot])
        writeThumbnailLocked(slot);
}

void flush()
{
    std::unique_lock lock(g_writerMutex);
    g_writerDone.wait_for(lock, std::chrono::seconds(10), [] { return g_writers == 0; });
}

std::vector<SlotInfo> slots()
{
    std::vector<SlotInfo> result(kSlots);
    for (int slot = 1; slot <= kSlots; ++slot)
        result[static_cast<size_t>(slot - 1)] = readSlotInfo(slot, true);
    return result;
}

void install(PS2Runtime &runtime)
{
    if (const char *env = std::getenv("RG_AUTO_SAVE"); env && *env)
        setAutoSaveEnabled(*env != '0');
    if (const char *env = std::getenv("RG_AUTO_SAVE_INTERVAL"); env && *env)
        setAutoSaveIntervalMinutes(std::atoi(env));
    if (const char *env = std::getenv("RG_AUTO_SAVE_NOTIFY"); env && *env)
    {
        if (std::strcmp(env, "none") == 0 || std::strcmp(env, "0") == 0)
            setAutoSaveNotify(AutoSaveNotify::None);
        else if (std::strcmp(env, "icon") == 0 || std::strcmp(env, "1") == 0)
            setAutoSaveNotify(AutoSaveNotify::Icon);
        else if (std::strcmp(env, "text") == 0 || std::strcmp(env, "2") == 0)
            setAutoSaveNotify(AutoSaveNotify::Text);
    }

    const char *script = std::getenv("RG_STATE_SCRIPT");
    if (!script || !*script)
        return;
    struct Step
    {
        bool save;
        int slot;
        double at;
    };
    std::vector<Step> steps;
    // "save 1@30": a command word, then slot@seconds.
    std::istringstream again(script);
    std::string command;
    for (std::string word; again >> word;)
    {
        if (word.find('@') == std::string::npos)
        {
            command = word;
            continue;
        }
        const size_t at = word.find('@');
        steps.push_back({command == "save", std::atoi(word.substr(0, at).c_str()),
                         std::atof(word.substr(at + 1).c_str())});
    }
    std::fprintf(stderr, "[savestate] script: %zu step(s)\n", steps.size());
    std::thread(
        [&runtime, steps]
        {
            const auto start = std::chrono::steady_clock::now();
            for (const Step &step : steps)
            {
                std::this_thread::sleep_until(start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                          std::chrono::duration<double>(step.at)));
                std::fprintf(stderr, "[savestate] script: %s slot %d\n", step.save ? "save" : "load", step.slot);
                if (step.save)
                    requestSave(runtime, step.slot);
                else if (step.slot == kAutoSlot)
                    requestAutoLoad(runtime); // Continue's state, as the home screen loads it
                else
                    requestLoad(runtime, step.slot);
            }
        })
        .detach();
}

} // namespace rg::savestate
