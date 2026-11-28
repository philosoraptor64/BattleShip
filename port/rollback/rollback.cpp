/* Rollback snapshots: save and restore the whole VS simulation between frames.
 *
 * A snapshot is the game's mutable globals (the __SSB64SNAP data and bss
 * sections, see snapshot_section.h), the used part of the scene arena's
 * general heap, and the used part of every live coroutine stack. Restoring
 * copies them back; suspended game threads then resume exactly where they
 * were. Only valid between frames, when no coroutine is running.
 *
 * SSB64_ROLLBACK_SYNCTEST=1 checks it every netplay battle frame: snapshot,
 * run the frame, hash the state, restore, re-run the frame as a
 * resimulation (no new input sampling, network, audio output or drawing),
 * hash again and compare. */
#include "bridge/audio_bridge.h"
#include "rollback.h"

#include "port_log.h"
#include "bridge/lbreloc_byteswap.h"
#include "resource/RelocPointerTable.h"
#include "rollback/snapshot_section.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#if SSB64_SNAPSHOT_SUPPORTED
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <unistd.h>
#include "n64net_input.h"
#include "n64net_reloc.h"
// This image's own Mach-O header: the executable's, or the module's when the
// game is built as a library (i64), where _mh_execute_header is the host's.
extern "C" void *__dso_handle;
static inline const struct mach_header_64 *PortThisImage() {
    return reinterpret_cast<const struct mach_header_64 *>(&__dso_handle);
}
#endif

extern "C" {
int gPortRollbackResim = 0;

struct PortMallocRegion {
    uint32_t id;
    void *start;
    void *end;
    void *ptr;
};
extern PortMallocRegion gSYTaskmanGeneralHeap;

struct PortAudioHeap { // libaudio ALHeap
    uint8_t *base;
    uint8_t *cur;
    int32_t len;
    int32_t count;
};
extern PortAudioHeap sSYAudioHeap;

size_t port_coroutine_snapshot_size(void);
size_t port_coroutine_snapshot_save(uint8_t *dst, size_t capacity);
void port_coroutine_snapshot_restore(const uint8_t *src, size_t size);

void syNetSyncHashTick(uint32_t *out_columns);
unsigned int syNetInputGetTick(void);
int syNetPeerCheckLocalPlayer(int player);
int port_rollback_game_in_battle(void);
int port_rollback_game_safe(void);
unsigned int port_rollback_scene_loads(void);
int syNetPeerSessionCheckActive(void);
int syNetPeerCheckRollbackEnabled(void);
void syNetPeerRecordTickHash(void);
int syNetInputResyncKeep(void **bases, unsigned long *sizes, int max);
void *port_service_thread_coroutine(int id);
int port_coroutine_resync_own(void *coroutine, size_t window, void **record, size_t *record_size, void **stack);
int syNetInputTakeRollbackTick(unsigned int *out_tick);
extern void *gPortSceneHeap;
extern const size_t gPortSceneHeapSize;
extern uint8_t gSYAudioHeapBuffer[];
int port_coroutine_resync_windows(void **bases, size_t window, int max, void **region, size_t *region_size,
                                  size_t *deepest);
void *syNetPeerResyncNet(void);
void syNetPeerReceiveRemoteInput(void);
int syNetPeerResyncPeerGone(void);
void syNetPeerResyncLoaded(void);
void syNetPeerResyncTestHooks(unsigned int tick);
void port_watchdog_note_yield(void);
}

namespace {

constexpr int kHashColumns = 12; // SYNETSYNC_COLUMN_NUM
const char *const kColumnNames[kHashColumns] = { "full",  "rng",    "battle", "fighters", "items",  "weapons",
                                                 "stage", "objman", "input",  "joints",   "camera", "vars" };

struct Section {
    uint8_t *base = nullptr;
    size_t size = 0;
};

struct GameSnapshot {
    std::vector<uint8_t> data;
    std::vector<uint8_t> bss;
    std::vector<uint8_t> adata; // the audio system's globals
    std::vector<uint8_t> abss;
    std::vector<uint8_t> arena;
    std::vector<uint8_t> audio; // allocated part of the audio heap
    std::vector<uint8_t> stacks;
    size_t relocMark = 0; // reloc token table journal position
    std::shared_ptr<const PortFixupState> fixups; // in-place fixup trackers
};

Section sData;
Section sBss;
Section sAData;   // the audio system's globals (snapshot_section.h): rolled back, but each machine's own in a resync
Section sABss;
bool sSectionsFound;

bool FindSections() {
#if SSB64_SNAPSHOT_SUPPORTED
    if (!sSectionsFound) {
        unsigned long size = 0;
        sData.base = getsectiondata(PortThisImage(), SSB64_SNAPSHOT_SEGMENT, "__data", &size);
        sData.size = size;
        sBss.base = getsectiondata(PortThisImage(), SSB64_SNAPSHOT_SEGMENT, "__bss", &size);
        sBss.size = size;
        sAData.base = getsectiondata(PortThisImage(), SSB64_SNAPSHOT_SEGMENT, "__adata", &size);
        sAData.size = sAData.base ? size : 0;
        sABss.base = getsectiondata(PortThisImage(), SSB64_SNAPSHOT_SEGMENT, "__abss", &size);
        sABss.size = sABss.base ? size : 0;
        sSectionsFound = (sData.base != nullptr && sBss.base != nullptr);
        if (sSectionsFound) {
            port_log("SSB64 Rollback: snapshot sections data=%zuKB bss=%zuKB audio data=%zuKB bss=%zuKB\n",
                     sData.size / 1024, sBss.size / 1024, sAData.size / 1024, sABss.size / 1024);
        }
    }
#endif
    return sSectionsFound;
}

// Copy into a snapshot buffer, keeping headroom so the slow growth of the
// heaps never reallocates (and re-faults) the buffer.
void CopyInto(std::vector<uint8_t> &dst, const uint8_t *src, size_t size) {
    if (dst.capacity() < size) {
        dst.reserve(size + 256 * 1024);
    }
    dst.resize(size);
    std::memcpy(dst.data(), src, size);
}

void Save(GameSnapshot &snap) {
    CopyInto(snap.data, sData.base, sData.size);
    CopyInto(snap.bss, sBss.base, sBss.size);
    CopyInto(snap.adata, sAData.base, sAData.size);
    CopyInto(snap.abss, sABss.base, sABss.size);

    const auto *start = static_cast<const uint8_t *>(gSYTaskmanGeneralHeap.start);
    const auto *ptr = static_cast<const uint8_t *>(gSYTaskmanGeneralHeap.ptr);
    CopyInto(snap.arena, start, static_cast<size_t>(ptr - start));
    CopyInto(snap.audio, sSYAudioHeap.base, static_cast<size_t>(sSYAudioHeap.cur - sSYAudioHeap.base));

    snap.stacks.resize(port_coroutine_snapshot_size());
    snap.stacks.resize(port_coroutine_snapshot_save(snap.stacks.data(), snap.stacks.size()));
    snap.relocMark = portRelocJournalMark();
    snap.fixups = portFixupStateCapture();
}

void Restore(const GameSnapshot &snap) {
    auto *arenaEnd = static_cast<uint8_t *>(gSYTaskmanGeneralHeap.ptr);

    std::memcpy(sData.base, snap.data.data(), sData.size);
    std::memcpy(sBss.base, snap.bss.data(), sBss.size);
    if (sAData.size != 0) {
        std::memcpy(sAData.base, snap.adata.data(), sAData.size);
    }
    if (sABss.size != 0) {
        std::memcpy(sABss.base, snap.abss.data(), sABss.size);
    }

    // The heap is a bump allocator over a zeroed arena: put back what was
    // allocated then, and re-zero what has been allocated since so later
    // allocations see the same memory they did the first time.
    auto *start = static_cast<uint8_t *>(gSYTaskmanGeneralHeap.start);
    std::memcpy(start, snap.arena.data(), snap.arena.size());
    if (arenaEnd > start + snap.arena.size()) {
        std::memset(start + snap.arena.size(), 0, arenaEnd - (start + snap.arena.size()));
    }

    // The audio heap only grows at load time; copy back what was allocated.
    std::memcpy(sSYAudioHeap.base, snap.audio.data(), snap.audio.size());

    port_coroutine_snapshot_restore(snap.stacks.data(), snap.stacks.size());
    portRelocJournalUndoTo(snap.relocMark);
    portFixupStateRestore(snap.fixups);
}

// SyncTest state: a ring of pre-frame snapshots and post-frame hashes,
// indexed by battle frame number.
constexpr int kRing = 16;
GameSnapshot sRing[kRing];
uint32_t sRingHash[kRing][kHashColumns];
uint32_t sFrame;          // battle frames run so far
uint32_t sValidFrames;    // consecutive frames with a ring snapshot
int sSyncTestEnabled = -1;
int sSyncTestDepth = 1;   // frames rewound per check
bool sSyncTestArmed;
unsigned int sSyncTestLoads;
uint32_t sSyncTestFrames;
uint32_t sSyncTestMismatches;
double sSaveUsecs, sRestoreUsecs, sResimUsecs;

double UsecsSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count();
}

void SaveTimed(GameSnapshot &snap) {
    auto t = std::chrono::steady_clock::now();
    Save(snap);
    sSaveUsecs += UsecsSince(t);
}

void ReportMismatch(uint32_t frame, const uint32_t *expected, const uint32_t *actual) {
    uint32_t mask = 0;
    for (int i = 0; i < kHashColumns; i++) {
        if (expected[i] != actual[i]) {
            mask |= 1u << i;
        }
    }
    if (mask == 0) {
        return;
    }
    sSyncTestMismatches++;
    if (sSyncTestMismatches <= 20) {
        char cols[160] = "";
        for (int i = 0; i < kHashColumns; i++) {
            if (mask & (1u << i)) {
                std::strncat(cols, kColumnNames[i], sizeof(cols) - std::strlen(cols) - 2);
                std::strncat(cols, " ", sizeof(cols) - std::strlen(cols) - 1);
            }
        }
        port_log("SSB64 Rollback: SYNCTEST MISMATCH frame=%u (rewound %d) tick=%u columns=%s\n", frame,
                 sSyncTestDepth, syNetInputGetTick(), cols);
    }
}

// SSB64_ROLLBACK_SYNCTEST_FULL=1: besides the hash columns, compare the
// WHOLE snapshot after the original frames with the one after resimulating
// them, and log every differing byte range once (first 200), with its
// address as in `nm -n BattleShip` (for data/bss). Finds state that only the
// normal frame writes (e.g. the renderer writing into game memory between
// frames), which the hash columns can miss.
int sFullCompare = -1;
GameSnapshot sFullBefore, sFullAfter;
uint32_t sFullDiffChecks, sFullDiffFrames;
std::vector<uint64_t> sFullSeen;  // (part << 40) | offset of logged ranges

void FullCompare(const char *part, int partId, const std::vector<uint8_t> &a, const std::vector<uint8_t> &b,
                 const void *base) {
    if (a.size() != b.size()) {
        port_log("SSB64 Rollback: FULLDIFF %s size %zu vs %zu\n", part, a.size(), b.size());
        return;
    }
    size_t i = 0;
    while (i < a.size()) {
        if (a[i] == b[i]) {
            i++;
            continue;
        }
        size_t j = i;
        while (j < a.size() && (a[j] != b[j] || (j + 8 < a.size() && a[j + 8] != b[j + 8]))) j++;
        const uint64_t key = (static_cast<uint64_t>(partId) << 40) | (i & ~static_cast<size_t>(63));
        if (std::find(sFullSeen.begin(), sFullSeen.end(), key) == sFullSeen.end() && sFullSeen.size() < 200) {
            sFullSeen.push_back(key);
            uint64_t nmAddr = 0;
#if SSB64_SNAPSHOT_SUPPORTED
            if (base != nullptr) {
                nmAddr = 0x100000000ull + (reinterpret_cast<uintptr_t>(base) + i -
                                           reinterpret_cast<uintptr_t>(PortThisImage()));
            }
#endif
            char hexA[100] = "", hexB[100] = "";
            const size_t from = i & ~static_cast<size_t>(15);
            for (size_t k = from; k < from + 32 && k < a.size(); k++) {
                std::snprintf(hexA + (k - from) * 3, 4, "%02x ", a[k]);
                std::snprintf(hexB + (k - from) * 3, 4, "%02x ", b[k]);
            }
            port_log("SSB64 Rollback: FULLDIFF frame=%u %s+0x%zx len=%zu nm=0x%llx\n  frame: %s\n  resim: %s\n", sFrame,
                     part, i, j - i, (unsigned long long)nmAddr, hexA, hexB);
        }
        sFullDiffFrames++;
        i = j;
    }
}

} // namespace

extern "C" int port_rollback_synctest_begin(void) {
    if (sSyncTestEnabled < 0) {
        const char *env = std::getenv("SSB64_ROLLBACK_SYNCTEST");
        sSyncTestEnabled = (env != nullptr) ? std::atoi(env) : 0;
        const char *depth = std::getenv("SSB64_ROLLBACK_SYNCTEST_FRAMES");
        if (depth != nullptr) {
            sSyncTestDepth = std::max(1, std::min(kRing - 1, std::atoi(depth)));
        }
    }
    sSyncTestArmed = false;
    if (!sSyncTestEnabled || !FindSections()) {
        return 0;
    }
    static bool journaling;
    if (!journaling) {
        journaling = true;
        portRelocJournalSetEnabled(1);
        port_log("SSB64 Rollback: synctest rewinding %d frame(s) every frame\n", sSyncTestDepth);
    }
    // Netplay VS battle, past the start barrier; with SSB64_ROLLBACK_SYNCTEST_MENUS=1 every frame of an online
    // session (title, menus, results too). Never rewind across a scene load.
    static int menus = -1;
    if (menus < 0) {
        const char *env = std::getenv("SSB64_ROLLBACK_SYNCTEST_MENUS");
        menus = (env != nullptr && env[0] == '1') ? 1 : 0;
    }
    static unsigned int loads;
    if (port_rollback_scene_loads() != loads) {
        loads = port_rollback_scene_loads();
        sValidFrames = 0;
    }
    if ((!syNetPeerCheckLocalPlayer(0) && !syNetPeerCheckLocalPlayer(1)) || syNetInputGetTick() < 1 ||
        !(port_rollback_game_safe() || (menus && syNetPeerSessionCheckActive()))) {
        sValidFrames = 0;
        return 0;
    }
    sSyncTestLoads = loads;
    SaveTimed(sRing[sFrame % kRing]);
    sSyncTestArmed = true;
    return 1;
}

extern "C" void port_rollback_synctest_end(void (*resimulate_frame)(void)) {
    if (!sSyncTestArmed) {
        return;
    }
    sSyncTestArmed = false;
    if (port_rollback_scene_loads() != sSyncTestLoads ||
        !(port_rollback_game_safe() || (std::getenv("SSB64_ROLLBACK_SYNCTEST_MENUS") && syNetPeerSessionCheckActive()))) {
        sValidFrames = 0; // the frame ended the battle or changed scenes; nothing to compare
        return;
    }
    syNetSyncHashTick(sRingHash[sFrame % kRing]);
    const unsigned int tick = syNetInputGetTick();
    sValidFrames++;
    sFrame++;

    if (sValidFrames < (uint32_t)sSyncTestDepth) {
        return;
    }
    // Rewind to before frame (sFrame - depth) and replay up to the present,
    // re-taking each snapshot on the way as rollback itself will.
    const uint32_t first = sFrame - sSyncTestDepth;
    if (sFullCompare < 0) {
        const char *env = std::getenv("SSB64_ROLLBACK_SYNCTEST_FULL");
        sFullCompare = (env != nullptr && env[0] == '1') ? 1 : 0;
    }
    if (sFullCompare) {
        Save(sFullBefore);
    }
    auto t = std::chrono::steady_clock::now();
    Restore(sRing[first % kRing]);
    sRestoreUsecs += UsecsSince(t);

    t = std::chrono::steady_clock::now();
    gPortRollbackResim = 1;
    for (uint32_t f = first; f < sFrame; f++) {
        if (f != first) {
            Save(sRing[f % kRing]);
        }
        resimulate_frame();
        uint32_t actual[kHashColumns];
        syNetSyncHashTick(actual);
        ReportMismatch(f, sRingHash[f % kRing], actual);
    }
    gPortRollbackResim = 0;
    sResimUsecs += UsecsSince(t);
    sSyncTestFrames++;
    if (sFullCompare) {
        Save(sFullAfter);
        sFullDiffChecks++;
        FullCompare("data", 1, sFullBefore.data, sFullAfter.data, sData.base);
        FullCompare("bss", 2, sFullBefore.bss, sFullAfter.bss, sBss.base);
        FullCompare("arena", 3, sFullBefore.arena, sFullAfter.arena, nullptr);
        FullCompare("audio", 4, sFullBefore.audio, sFullAfter.audio, nullptr);
        FullCompare("stacks", 5, sFullBefore.stacks, sFullAfter.stacks, nullptr);
        if (sFullDiffChecks % 600 == 0) {
            port_log("SSB64 Rollback: FULLDIFF checks=%u differing ranges=%u (distinct logged %zu)\n",
                     sFullDiffChecks, sFullDiffFrames, sFullSeen.size());
        }
    }

    if (syNetInputGetTick() != tick) {
        sSyncTestMismatches++;
        port_log("SSB64 Rollback: SYNCTEST tick mismatch %u vs %u\n", syNetInputGetTick(), tick);
    }
    // Keep reloc journal history only as far back as the oldest snapshot.
    portRelocJournalForgetBefore(sRing[(sFrame - std::min<uint32_t>(sValidFrames, kRing - 1)) % kRing].relocMark);

    if (sSyncTestFrames % 600 == 0) {
        const GameSnapshot &snap = sRing[(sFrame - 1) % kRing];
        port_log("SSB64 Rollback: synctest checks=%u depth=%d mismatches=%u avg save=%.0fus restore=%.0fus "
                 "resim(all %d)=%.0fus snapshot=%zuKB (arena %zuKB, stacks %zuKB)\n",
                 sSyncTestFrames, sSyncTestDepth, sSyncTestMismatches, sSaveUsecs / sSyncTestFrames,
                 sRestoreUsecs / sSyncTestFrames, sSyncTestDepth, sResimUsecs / sSyncTestFrames,
                 (snap.data.size() + snap.bss.size() + snap.arena.size() + snap.audio.size() + snap.stacks.size()) /
                     1024,
                 snap.arena.size() / 1024, snap.stacks.size() / 1024);
        port_log("SSB64 Rollback: snapshot parts data=%zuKB bss=%zuKB arena=%zuKB audio=%zuKB stacks=%zuKB\n",
                 snap.data.size() / 1024, snap.bss.size() / 1024, snap.arena.size() / 1024, snap.audio.size() / 1024,
                 snap.stacks.size() / 1024);
    }
}

/* ------------------------------------------------------------------------
 * Netplay rollback (SSB64_NETPLAY_ROLLBACK=1).
 *
 * Every battle frame starts by snapshotting the state before its tick into
 * a ring keyed by tick. When netinput reports that a remote input arrived
 * for an already-simulated tick and differs from the prediction it ran with,
 * the next frame restores the snapshot from before that tick and
 * resimulates up to the present with the corrected input, re-taking the
 * snapshots on the way; then the frame runs normally. */
namespace {
GameSnapshot sRbRing[kRing];
uint32_t sRbRingTick[kRing];
// Frame number of each saved state: menus have frames that read no input (several frames start at one tick), so a
// rollback re-runs exactly as many frames as were run since that state, not "until the tick comes back".
uint64_t sRbRingFrame[kRing];
// Scene loads so far when each state was saved: a rollback may not cross a scene load (nothing undoes one), but a
// state saved after the load is good, even if the load happened inside a replay just before it.
unsigned int sRbRingLoads[kRing];
uint64_t sRbFrameNo;
unsigned int sRbSceneLoads;
bool sRbRingCleared;
bool sRbArmed;
uint32_t sRbRollbacks, sRbResimFrames, sRbMaxDepth, sRbTooDeep, sRbFrames;
double sRbUsecs;
double sRbSaveUsecs;

// SSB64_ROLLBACK_TRACE_FRAMES=1: log the tick every live and replayed frame starts at (replays must re-run the same ticks)
bool RbTraceFrames() {
    static const bool on = std::getenv("SSB64_ROLLBACK_TRACE_FRAMES") != nullptr;
    return on;
}

void RbClearRing() {
    for (uint32_t &t : sRbRingTick) {
        t = UINT32_MAX;
    }
    sRbRingCleared = true;
}
void RbReplay(uint32_t tick, void (*resimulate_frame)(void), uint64_t f0, uint64_t maxFrames);
} // namespace
extern "C" size_t port_rollback_resync_size(void);
namespace {
void ResyncCapturePoint(uint32_t tick);
void RbRollback(uint32_t from, uint32_t tick, void (*resimulate_frame)(void)) {
    const uint32_t depth = tick - from;
    if (sRbRingTick[from % kRing] != from || sRbRingLoads[from % kRing] != port_rollback_scene_loads()) {
        // Older than the ring: the window (SSB64_NETPLAY_ROLLBACK_WINDOW)
        // should make this impossible. The peers have now diverged.
        sRbTooDeep++;
        port_log("SSB64 Rollback: cannot roll back %u ticks (from %u at %u): no snapshot\n", depth, from, tick);
    } else {
        auto t = std::chrono::steady_clock::now();
        const uint64_t frames = sRbFrameNo - sRbRingFrame[from % kRing];
        Restore(sRbRing[from % kRing]);
        for (uint32_t &rt : sRbRingTick) {
            if (rt != UINT32_MAX && rt > from) {
                rt = UINT32_MAX; // re-taken below
            }
        }
        // Re-run until the tick is back where it was, not a count of frames: how many frames a tick takes
        // isn't part of the game state (in the menus a frame can wait on a framebuffer the renderer still
        // holds, and read no input), so a replayed frame can take an input the original frame didn't, and a
        // frame count then ends a tick late (seen 2026-11-21: "ended at tick 11, expected 10", then DESYNC).
        RbReplay(tick, resimulate_frame, sRbRingFrame[from % kRing], 2 * (sRbFrameNo - sRbRingFrame[from % kRing]) + 8);
        (void)frames;
        sRbUsecs += UsecsSince(t);
        sRbRollbacks++;
        sRbMaxDepth = std::max(sRbMaxDepth, depth);
    }
}

// Replays frames (no drawing or sound) from the state now until the tick is `tick` again, saving each tick's
// first frame into the ring (a rollback, or a live resync's replay from the host's state of an earlier tick).
void RbReplay(uint32_t tick, void (*resimulate_frame)(void), uint64_t f0, uint64_t maxFrames) {
    {
        gPortRollbackResim = 1;
        for (uint64_t f = f0, n = 0; syNetInputGetTick() < tick && n < maxFrames; f++, n++) {
            const uint32_t cur = syNetInputGetTick();
            if (sRbRingTick[cur % kRing] != cur) { // the first frame that starts at this tick
                Save(sRbRing[cur % kRing]);
                sRbRingTick[cur % kRing] = cur;
                sRbRingFrame[cur % kRing] = f;
                sRbRingLoads[cur % kRing] = port_rollback_scene_loads();
                ResyncCapturePoint(cur);
            }
            if (RbTraceFrames()) {
                port_log("SSB64 RbTrace resim frame=%llu tick=%u scene=%u\n", (unsigned long long)f, syNetInputGetTick(),
                         port_rollback_scene_loads());
            }
            resimulate_frame();
            if (port_rollback_game_in_battle()) { // (the fighter list is only valid in a battle)
                syNetPeerRecordTickHash();
            }
            sRbResimFrames++;
        }
        gPortRollbackResim = 0;
        if (syNetInputGetTick() != tick) {
            port_log("SSB64 Rollback: resimulation ended at tick %u, expected %u\n", syNetInputGetTick(), tick);
        }
    }
}

/* Resync after a desync (n64net_resync_*): the snapshot's parts in a form another device can load (n64net_reloc.h).
 * Globals, the scene heap, the reloc token table and the top of every coroutine stack (24 slots, 192 KB each; a
 * deeper live stack refuses the save). The audio system stays each machine's own (it runs on each one's timing, and
 * the host's copy didn't fit the guest's: crashes in the voice handler): its sections, heap and thread. Regions:
 * this image, i64's arena, the scene heap, the stack region and the audio BLOBs (each its own, so a pointer into
 * them moves with them). */
// resync lines also on stderr (port_log is buffered: a crash right after a load lost them)
#define RSLOG(...) do { port_log(__VA_ARGS__); std::fprintf(stderr, __VA_ARGS__); } while (0)
constexpr int kResyncStacks = 24;
constexpr size_t kResyncStackWindow = 192 * 1024;
n64net_reloc sReloc;
size_t sResyncFreeSpan = 0;   // the token free list's span index
bool sResyncLoaded;

int ResyncSpans(n64net_reloc_span *sp) {
    void *slots, *freeList, *next, *stacks[kResyncStacks], *region;
    size_t slotsBytes, freeUsed, freeCap, nextSize, regionSize, deepest;
    if (!FindSections() || gPortSceneHeap == nullptr ||
        !portRelocResyncSpans(&slots, &slotsBytes, &freeList, &freeUsed, &freeCap, &next, &nextSize) ||
        port_coroutine_resync_windows(stacks, kResyncStackWindow, kResyncStacks, &region, &regionSize, &deepest) !=
            kResyncStacks) {
        return 0;
    }
    if (deepest > kResyncStackWindow) {
        RSLOG("SSB64 Resync: a coroutine stack uses %zu KB (room %zu KB): no resync now\n", deepest >> 10,
                 kResyncStackWindow >> 10);
        return 0;
    }
    n64net_reloc_free(&sReloc);
    if (!n64net_reloc_init(&sReloc, PortThisImage())) {
        return 0;
    }
    n64net_reloc_add(&sReloc, (const void *)(uintptr_t)0x110000000ull, (size_t)(576ull << 20));   // i64's arena
    n64net_reloc_add(&sReloc, gPortSceneHeap, gPortSceneHeapSize);
    n64net_reloc_add(&sReloc, region, regionSize);
    {   // the audio BLOBs (sample data the wavetables point into; malloc'd by the resource manager)
        const void *bases[8];
        size_t sizes[8];
        const int nb = portAudioResyncBlobs(bases, sizes, 8);
        for (int i = 0; i < nb; i++) {
            n64net_reloc_add(&sReloc, bases[i], sizes[i]);
        }
    }
    {   // the audio thread (its globals and heap are not spans): its coroutine record and stack
        void *record, *stack;
        size_t recordSize;
        if (!port_coroutine_resync_own(port_service_thread_coroutine(4), kResyncStackWindow, &record, &recordSize,
                                       &stack)) {
            RSLOG("SSB64 Resync: no audio thread coroutine: no resync now\n");
            return 0;
        }
        n64net_reloc_keep(&sReloc, record, recordSize);
        n64net_reloc_keep(&sReloc, stack, kResyncStackWindow);
    }
    {   // this machine's own input slots (local/remote) and hardware reads
        void *bases[4];
        unsigned long sizes[4];
        const int nk = syNetInputResyncKeep(bases, sizes, 4);
        for (int i = 0; i < nk; i++) {
            n64net_reloc_keep(&sReloc, bases[i], sizes[i]);
        }
    }
    int n = 0;
    auto span = [&](void *base, size_t used, size_t cap) {
        sp[n].base = base;
        sp[n].used = used;
        sp[n].cap = cap;
        n++;
    };
    span(sData.base, sData.size, sData.size);
    span(sBss.base, sBss.size, sBss.size);
    span(gPortSceneHeap, gPortSceneHeapSize, gPortSceneHeapSize);
    span(slots, slotsBytes, slotsBytes);
    sResyncFreeSpan = (size_t)n;
    span(freeList, freeUsed, freeCap);
    span(next, nextSize, nextSize);
    for (int i = 0; i < kResyncStacks; i++) {
        span(stacks[i], kResyncStackWindow, kResyncStackWindow);
    }
    return n;
}

// Live resync (n64net_resync_set_live; SSB64_NETPLAY_RESYNC_HOLD=1: always hold): nobody stops. The state at the
// hold tick is copied (the spans' used bytes; the per-device ranges kept as they map into the copy); a worker
// thread encodes the copy (port_rollback_resync_save); the guest loads the host's state a few ticks later and
// replays from the hold tick (port_rollback_frame_begin).
std::vector<uint8_t> sCapBytes;
std::atomic<bool> sCapPrepBusy{false};   // a thread makes the copy's room (~30 MB: fresh pages cost ~60 ms)
uint32_t sCapPrepFor = UINT32_MAX;
n64net_reloc_span sCapSpans[N64NET_RELOC_MAX_SPANS];
int sCapN = 0;
bool sCapValid = false;
n64net_reloc sRelocEnc;

void ResyncCapture(void *) {
    const auto t0 = std::chrono::steady_clock::now();
    n64net_reloc_span sp[N64NET_RELOC_MAX_SPANS];
    sCapValid = false;
    const int n = ResyncSpans(sp);
    if (n == 0) {
        return;   // (a stack too deep: the state saved is refused)
    }
    size_t total = 0;
    for (int i = 0; i < n; i++) total += (sp[i].used + 7) & ~(size_t)7;
    while (sCapPrepBusy.load()) std::this_thread::yield();   // (normally long done: it starts ~40 ticks before)
    sCapBytes.resize(total);
    size_t at = 0;
    for (int i = 0; i < n; i++) {
        if (sp[i].used) std::memcpy(sCapBytes.data() + at, sp[i].base, sp[i].used);
        sCapSpans[i] = { sCapBytes.data() + at, sp[i].used, sp[i].cap };
        at += (sp[i].used + 7) & ~(size_t)7;
    }
    // the regions and per-device ranges as now; the ranges inside a span moved into the copy (vm: the worker's)
    sRelocEnc = sReloc;
    sRelocEnc.vm = nullptr;
    sRelocEnc.num_vm = sRelocEnc.cap_vm = 0;
    for (int k = 0; k < sRelocEnc.num_keep; k++) {
        n64net_reloc_range &r = sRelocEnc.keep[k];
        for (int i = 0; i < n; i++) {
            const uint64_t lo = (uint64_t)(uintptr_t)sp[i].base, hi = lo + sp[i].used;
            if (r.lo >= lo && r.hi <= hi) {
                const uint64_t c = (uint64_t)(uintptr_t)sCapSpans[i].base;
                r.hi = c + (r.hi - lo);
                r.lo = c + (r.lo - lo);
                break;
            }
        }
    }
    sCapN = n;
    sCapValid = true;
    RSLOG("SSB64 Resync: state captured (%zu KB), %.2f ms\n", total >> 10, UsecsSince(t0) / 1000.0);
}

void ResyncCapturePoint(uint32_t tick) {
    if (auto *net = static_cast<n64net_input *>(syNetPeerResyncNet())) n64net_resync_capture_point(net, tick);
}

// a live resync started (its hold tick ahead): make the copy's room on another thread now
void ResyncPrepare(n64net_input *net) {
    uint32_t hold = 0;
    if (n64net_resync_status(net, &hold, nullptr) != 1 || hold == sCapPrepFor) return;
    if (sCapPrepBusy.load()) return;
    sCapPrepFor = hold;
    const size_t want = port_rollback_resync_size();
    sCapPrepBusy = true;
    std::thread([want] {
        if (sCapBytes.size() < want) sCapBytes.resize(want);   // (zero-filled: every page touched)
        sCapPrepBusy = false;
    }).detach();
}

bool ResyncLive() {
    static int on = -1;
    if (on < 0) on = std::getenv("SSB64_NETPLAY_RESYNC_HOLD") == nullptr;
    return on != 0;
}

// Frame boundary, online: every machine holds at the host's tick while the host's state comes over. A rollback
// that comes in meanwhile is replayed first. Returns true if the host's state was loaded.
bool ResyncHold(uint32_t tick, void (*resimulate_frame)(void)) {
    auto *net = static_cast<n64net_input *>(syNetPeerResyncNet());
    if (net == nullptr) {
        return false;
    }
    sResyncLoaded = false;
    std::chrono::steady_clock::time_point start;
    bool held = false;
    while (n64net_resync_hold(net, tick)) {
        if (!held) {
            held = true;
            start = std::chrono::steady_clock::now();
            RSLOG("SSB64 Resync: tick %u: holding for the resync\n", tick);
        }
        syNetPeerReceiveRemoteInput();
        n64net_input_resend(net);
        unsigned int from;
        if (syNetInputTakeRollbackTick(&from) && from < tick) {
            RbRollback(from, tick, resimulate_frame);
            continue;
        }
        if (syNetPeerResyncPeerGone()) {
            break;
        }
        port_watchdog_note_yield();
        usleep(300);
    }
    if (held) {
        RSLOG("SSB64 Resync: tick %u: hold over after %.2f s%s\n", tick, UsecsSince(start) / 1e6,
                 sResyncLoaded ? " (the host's state is loaded)" : "");
    }
    if (sResyncLoaded) {
        syNetPeerResyncLoaded();
    }
    return sResyncLoaded;
}

} // namespace

extern "C" int port_rollback_frame_begin(void (*resimulate_frame)(void)) {
    sRbArmed = false;
    if (!syNetPeerCheckRollbackEnabled() || !FindSections()) {
        return 0;
    }
    const uint32_t tick = syNetInputGetTick();
    auto *rnet = static_cast<n64net_input *>(syNetPeerResyncNet());
    if (tick < 1 || !port_rollback_game_safe()) {
        if (rnet) n64net_resync_set_live(rnet, nullptr);   // (no rollback here: a resync holds)
        if (!sRbRingCleared) {
            RbClearRing();
        }
        return 0;
    }
    if (rnet) n64net_resync_set_live(rnet, ResyncLive() ? ResyncCapture : nullptr);
    if (port_rollback_scene_loads() != sRbSceneLoads) {
        // a scene loaded (on confirmed inputs only): nothing before it can be rewound (the per-state load count
        // below refuses those). Wiping the whole ring here also dropped states saved after the load, when it
        // happened inside a replay: a wrong guess right after it then had nothing to roll back to (2026-11-21).
        sRbSceneLoads = port_rollback_scene_loads();
    }
    static bool journaling;
    if (!journaling) {
        journaling = true;
        portRelocJournalSetEnabled(1);
        RbClearRing();
        port_log("SSB64 Rollback: netplay rollback enabled (ring %d)\n", kRing);
    }
    sRbRingCleared = false;

    unsigned int from;
    if (syNetInputTakeRollbackTick(&from) && from < tick) {
        RbRollback(from, tick, resimulate_frame);
    }
    syNetPeerResyncTestHooks(tick);
    uint32_t rfrom;
    if (rnet && ResyncLive()) ResyncPrepare(rnet);
    if (rnet && n64net_resync_take(rnet, tick, &rfrom)) {   // live: the host's state of tick rfrom, loaded
        syNetPeerResyncLoaded();
        RbClearRing();   /* the old states are from another timeline; the replay saves new ones */
        const auto t = std::chrono::steady_clock::now();
        if (rfrom < tick) RbReplay(tick, resimulate_frame, sRbFrameNo - (tick - rfrom), 2 * (uint64_t)(tick - rfrom) + 8);
        RSLOG("SSB64 Resync: the host's state of tick %u taken at tick %u, %u ticks replayed in %.1f ms\n", rfrom, tick,
              tick - rfrom, UsecsSince(t) / 1000.0);
    }
    if (ResyncHold(tick, resimulate_frame)) {
        RbClearRing();   /* the host's state: the old states are from another timeline */
    }
    auto saveStart = std::chrono::steady_clock::now();
    if (sRbRingTick[tick % kRing] != tick) { // keep the first frame that starts at this tick
        Save(sRbRing[tick % kRing]);
        sRbRingTick[tick % kRing] = tick;
        sRbRingFrame[tick % kRing] = sRbFrameNo;
        sRbRingLoads[tick % kRing] = port_rollback_scene_loads();
        ResyncCapturePoint(tick);
    }
    sRbSaveUsecs += UsecsSince(saveStart);
    if (RbTraceFrames()) {
        port_log("SSB64 RbTrace live frame=%llu tick=%u scene=%u\n", (unsigned long long)sRbFrameNo, tick,
                 port_rollback_scene_loads());
    }
    sRbFrameNo++;

    const uint32_t oldest = (tick >= kRing - 1) ? tick - (kRing - 1) : 0;
    if (sRbRingTick[oldest % kRing] == oldest) {
        portRelocJournalForgetBefore(sRbRing[oldest % kRing].relocMark);
    }
    sRbArmed = true;
    return 1;
}

extern "C" void port_rollback_frame_end(void) {
    if (!sRbArmed) {
        return;
    }
    sRbArmed = false;
    if (port_rollback_game_in_battle()) { // (the fighter list is only valid in a battle)
        syNetPeerRecordTickHash();
    }
    if (++sRbFrames % 600 == 0) {
        port_log("SSB64 Rollback: frames=%u rollbacks=%u resimulated=%u (avg depth %.1f, max %u) too_deep=%u "
                 "avg rollback=%.0fus avg save=%.0fus\n",
                 sRbFrames, sRbRollbacks, sRbResimFrames,
                 sRbRollbacks ? (double)sRbResimFrames / sRbRollbacks : 0.0, sRbMaxDepth, sRbTooDeep,
                 sRbRollbacks ? sRbUsecs / sRbRollbacks : 0.0, sRbSaveUsecs / sRbFrames);
    }
}

extern "C" size_t port_rollback_resync_size(void) {
    // from the fixed rooms (at a session's start the scene heap and the stacks may not exist yet); ResyncSpans
    // makes the same spans
    if (!FindSections()) {
        return 0;
    }
    portRelocResyncReserve();   // the token table's fixed room now, not in the middle of a battle
    return sizeof(n64net_reloc_header) + ((sData.size + 7) & ~(size_t)7) + ((sBss.size + 7) & ~(size_t)7) +
           gPortSceneHeapSize + portRelocResyncBytes() + kResyncStacks * kResyncStackWindow;
}

extern "C" void port_rollback_resync_save(void *user, uint8_t *out) {
    (void)user;
    n64net_reloc_span sp[N64NET_RELOC_MAX_SPANS];
    n64net_reloc_stats st;
    if (sCapValid) {   // live: encode the capture (n64net's worker thread; the game goes on)
        const auto t0 = std::chrono::steady_clock::now();
        sCapValid = false;
        n64net_reloc_scan(&sRelocEnc);
        n64net_reloc_save(&sRelocEnc, sCapSpans, sCapN, out, &st);
        RSLOG("SSB64 Resync: state (captured): %d spans, %llu words in regions, %llu elsewhere, %llu split, %.1f ms "
              "(worker thread)\n", sCapN, (unsigned long long)st.region_ptrs, (unsigned long long)st.foreign,
              (unsigned long long)st.split, UsecsSince(t0) / 1000.0);
        return;
    }
    const int n = ResyncSpans(sp);
    if (n == 0) {   // (a stack too deep): a state the others refuse
        std::memset(out, 0, sizeof(n64net_reloc_header));
        return;
    }
    n64net_reloc_scan(&sReloc);
    n64net_reloc_save(&sReloc, sp, n, out, &st);
    RSLOG("SSB64 Resync: state: %d spans, %llu words in regions, %llu elsewhere, %llu split\n", n,
             (unsigned long long)st.region_ptrs, (unsigned long long)st.foreign, (unsigned long long)st.split);
    if (const char *dir = std::getenv("SSB64_NETPLAY_RELOC_DUMP")) {   // test: <dir>/ssb64-resync-<pid>.bin
        char path[1024];
        std::snprintf(path, sizeof(path), "%s/ssb64-resync-%d.bin", dir, (int)getpid());
        if (FILE *f = std::fopen(path, "wb")) {
            std::fwrite(out, 1, n64net_reloc_state_size_r(&sReloc, sp, n), f);
            std::fclose(f);
        }
    }
}

extern "C" void port_rollback_resync_load(void *user, const uint8_t *in) {
    (void)user;
    n64net_reloc_span sp[N64NET_RELOC_MAX_SPANS];
    n64net_reloc_stats st;
    size_t used[N64NET_RELOC_MAX_SPANS];
    portRelocResyncBeforeLoad();
    const int n = ResyncSpans(sp);
    sResyncLoaded = false;
    if (n == 0) {
        portRelocResyncAfterLoad(0);   // (nothing loaded: an empty free list would be wrong, but so is the match)
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (sRelocEnc.num_vm > 0 && sRelocEnc.vm) {   // live: the map the worker thread just scanned (~10 ms here)
        free(sReloc.vm);
        sReloc.vm = sRelocEnc.vm;
        sReloc.num_vm = sRelocEnc.num_vm;
        sReloc.cap_vm = sRelocEnc.cap_vm;
        sRelocEnc.vm = nullptr;
        sRelocEnc.num_vm = sRelocEnc.cap_vm = 0;
    } else {
        n64net_reloc_scan(&sReloc);
    }
    sResyncLoaded = n64net_reloc_load(&sReloc, sp, n, in, used, &st) != 0;
    RSLOG("SSB64 Resync: load took %.1f ms\n", UsecsSince(t0) / 1000.0);
    RSLOG("SSB64 Resync: load %s: %llu words kept, %llu translated, %llu own pointers, %llu matched, %llu "
             "guessed\n", sResyncLoaded ? "done" : "REFUSED", (unsigned long long)st.same,
             (unsigned long long)st.translated, (unsigned long long)st.own_pointer, (unsigned long long)st.matched,
             (unsigned long long)st.guessed);
    portRelocResyncAfterLoad(sResyncLoaded ? used[sResyncFreeSpan] : 0);
    if (const char *dir = std::getenv("SSB64_NETPLAY_RELOC_DUMP"); dir && sResyncLoaded) {   // the state after the load
        const size_t size = n64net_reloc_state_size_r(&sReloc, sp, n);
        if (uint8_t *after = static_cast<uint8_t *>(std::malloc(size))) {
            char path[1024];
            n64net_reloc_save(&sReloc, sp, n, after, &st);
            std::snprintf(path, sizeof(path), "%s/ssb64-resync-%d-after.bin", dir, (int)getpid());
            if (FILE *f = std::fopen(path, "wb")) {
                std::fwrite(after, 1, size, f);
                std::fclose(f);
            }
            std::free(after);
        }
    }
}

/* Re-entry (the game stopped inside a launcher): free the snapshot ring and
 * the SyncTest copies (~2.4 MB each, 16+ of them after an online run). */
extern "C" void portRollbackReleaseForReentry(void)
{
    for (auto &snap : sRing) {
        snap = GameSnapshot();
    }
    for (auto &snap : sRbRing) {  // netplay rollback's ring
        snap = GameSnapshot();
    }
    sFullBefore = GameSnapshot();
    sFullAfter = GameSnapshot();
    std::vector<uint64_t>().swap(sFullSeen);
}
