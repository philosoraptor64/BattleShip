#include "RelocPointerTable.h"

#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <vector>
#include <spdlog/spdlog.h>
#if defined(__APPLE__)
#include "../i64/n64_bigblock.h"
#endif

/* The table (4 MB+) straight from the system on Apple: freed at every re-entry, and the system allocator keeps
 * freed large blocks until the process exits (n64_bigblock.h). Fresh mappings are zero, like calloc. */
static void *SlotsAlloc(size_t bytes)
{
#if defined(__APPLE__)
    if (void *p = n64_big_alloc(bytes)) return p;
#endif
    return calloc(1, bytes);
}
static void SlotsFree(void *p)
{
#if defined(__APPLE__)
    if (n64_big_free(p)) return;
#endif
    free(p);
}
static void *SlotsGrow(void *old, size_t oldBytes, size_t newBytes)
{
    void *p = SlotsAlloc(newBytes);
    if (p != nullptr && old != nullptr) {
        memcpy(p, old, oldBytes);
        SlotsFree(old);
    }
    return p;
}

/**
 * Per-slot generational handle table mapping 32-bit token ↔ 64-bit pointer.
 *
 * Token layout: [12 bits slot-generation][20 bits slot-index]
 *   - Slot generations are PER-SLOT, not global. Each slot starts at gen 1
 *     and bumps on every release (reuse). A token resolves only if its
 *     embedded gen matches the slot's current gen — stale tokens (whose
 *     slot has been reused) fail decode and resolve to NULL.
 *   - 1M indices, 4096 generations per slot — effectively infinite reuse
 *     headroom in any realistic session.
 *
 * Why per-slot instead of global gen:
 *   Earlier design bumped a single global gen on every scene reset and
 *   memset'd the entire table. That invalidated tokens for files in the
 *   intern buffer (mainmotion, submotion, model, special1-4, shieldpose)
 *   which legitimately persist across scenes — their underlying memory is
 *   still valid, but the tokens encoding it had a stale gen. Downstream
 *   resolvers returned NULL, downstream consumers (gcSetupCustomDObjs,
 *   ftMainSetStatus joint init, etc.) didn't always NULL-check, and
 *   crashed. With per-slot gens we never artificially invalidate a slot
 *   whose memory is still live; portRelocInvalidateRange() selectively
 *   bumps only those slots whose backing pointer falls in a recycled
 *   memory range (scene arena, freed reloc file, etc.).
 *
 * Recovery: invalidated slots go on a free list; subsequent registrations
 * pull from it before extending sNextIndex. The table doesn't grow without
 * bound across long sessions.
 */

namespace {

struct Slot {
    void *ptr;
    uint32_t gen;        /* 0 = unregistered (token gen=0 always invalid).
                          * 1..GEN_MAX = registered; reuse bumps. */
};

constexpr uint32_t TOKEN_GENERATION_SHIFT = 20;
constexpr uint32_t TOKEN_INDEX_MASK       = 0x000FFFFFu;       /* 20 bits = 1M-1 */
constexpr uint32_t TOKEN_GENERATION_MAX   = 0xFFFu;            /* 12 bits */
constexpr uint32_t INITIAL_CAPACITY       = 256 * 1024;        /* ~4 MB initial. */

static Slot     *sSlots       = nullptr;
static uint32_t  sNextIndex   = 1;                              /* Index 0 reserved. */
static uint32_t  sCapacity    = 0;

/* Free list of indices whose slots were invalidated (memset to NULL via
 * portRelocInvalidateRange). Reused FIFO-ish so that recently-freed
 * tokens don't collide with brand-new ones in test scenarios. Vector is
 * a small overhead per slot but the simplicity is worth it. */
static std::vector<uint32_t> sFreeIndices;

/* Rollback undo journal. While enabled, every slot change is recorded with
 * the slot's previous value, so portRelocJournalUndoTo() can put the table
 * back exactly as it was at a snapshot: a resimulated file load then mints
 * the same tokens it did the first time. Marks are absolute positions;
 * sJournalBase is the position of sJournal[0]. */
enum JournalKind : uint8_t { JOURNAL_REGISTER_NEW, JOURNAL_REGISTER_REUSED, JOURNAL_INVALIDATE };

struct JournalEntry {
    Slot old;
    uint32_t index;
    uint32_t oldNextIndex;
    JournalKind kind;
};

static bool sJournalEnabled = false;
static std::vector<JournalEntry> sJournal;
static size_t sJournalBase = 0;

static void journal(JournalKind kind, uint32_t index, uint32_t oldNextIndex)
{
    if (sJournalEnabled) {
        sJournal.push_back({ sSlots[index], index, oldNextIndex, kind });
    }
}

static void ensureCapacity(void)
{
    if (sSlots == nullptr) {
        sCapacity = INITIAL_CAPACITY;
        sSlots = (Slot *)SlotsAlloc((size_t)sCapacity * sizeof(Slot));
        /* DIAG (SSB64_RELOC_GEN_SEED=<n>): pre-age every slot's generation.
         * Token top byte = gen >> 4, so gens 16..31 mint 0x01xxxxxx tokens
         * (G_VTX opcode) and 4048..4063 mint 0xFDxxxxxx (SETTIMG) — the
         * bands where a tokenized chain slot masquerades as a GBI command
         * to the chain-walk texture/vertex fixup. Seeding 15 arms the
         * G_VTX band from the very first registration instead of after
         * ~13 scene transitions. Zero cost when unset. */
        if (sSlots != nullptr) {
            const char *seed_env = getenv("SSB64_RELOC_GEN_SEED");
            if (seed_env != nullptr) {
                uint32_t seed = (uint32_t)strtoul(seed_env, nullptr, 0) & TOKEN_GENERATION_MAX;
                for (uint32_t i = 0; i < sCapacity; i++) {
                    sSlots[i].gen = seed;
                }
                spdlog::warn("RelocPointerTable: DIAG generation seed = {}", seed);
            }
        }
        return;
    }
    if (sNextIndex >= sCapacity) {
        uint32_t newCapacity = sCapacity * 2;
        if (newCapacity > TOKEN_INDEX_MASK) {
            spdlog::error("RelocPointerTable: token index capacity exhausted");
            abort();
        }
        spdlog::info("RelocPointerTable: growing {} -> {} entries",
                     sCapacity, newCapacity);
        Slot *grown = (Slot *)SlotsGrow(sSlots, (size_t)sCapacity * sizeof(Slot), (size_t)newCapacity * sizeof(Slot));
        if (grown == nullptr) {
            spdlog::error("RelocPointerTable: out of memory growing to {} entries", newCapacity);
            abort();
        }
        sSlots = grown;
        memset(sSlots + sCapacity, 0, (newCapacity - sCapacity) * sizeof(Slot));
        sCapacity = newCapacity;
    }
}

static uint32_t bumpSlotGeneration(uint32_t gen)
{
    /* gen 0 reserved for "unregistered". Bump to 1 on first register;
     * cycle 1..TOKEN_GENERATION_MAX with wrap back to 1. */
    if (gen == 0) return 1;
    if (gen >= TOKEN_GENERATION_MAX) return 1;
    return gen + 1;
}

static uint32_t makeToken(uint32_t index, uint32_t gen)
{
    return (gen << TOKEN_GENERATION_SHIFT) | (index & TOKEN_INDEX_MASK);
}

static bool decodeToken(uint32_t token, uint32_t *outIndex)
{
    uint32_t tokenGen   = token >> TOKEN_GENERATION_SHIFT;
    uint32_t tokenIndex = token & TOKEN_INDEX_MASK;
    if (token == 0 || tokenGen == 0 || tokenIndex == 0 || tokenIndex >= sNextIndex) {
        return false;
    }
    if (sSlots == nullptr) {
        return false;
    }
    if (sSlots[tokenIndex].gen != tokenGen) {
        return false;
    }
    *outIndex = tokenIndex;
    return true;
}

} /* namespace */

extern "C" {

uint32_t portRelocRegisterPointer(void *ptr)
{
    if (ptr == nullptr) {
        return 0;
    }
    ensureCapacity();

    uint32_t index;
    uint32_t gen;
    if (!sFreeIndices.empty()) {
        /* Reuse a previously-invalidated slot. The slot's gen has already
         * been bumped on invalidation; we just set the ptr. */
        index = sFreeIndices.back();
        sFreeIndices.pop_back();
        journal(JOURNAL_REGISTER_REUSED, index, sNextIndex);
        if (sSlots[index].gen == 0) {
            /* Shouldn't happen — invalidation bumps gen — but recover. */
            sSlots[index].gen = 1;
        }
        gen = sSlots[index].gen;
    } else {
        index = sNextIndex++;
        ensureCapacity();
        journal(JOURNAL_REGISTER_NEW, index, index);
        gen = bumpSlotGeneration(sSlots[index].gen);
        sSlots[index].gen = gen;
    }
    sSlots[index].ptr = ptr;
    return makeToken(index, gen);
}

void *portRelocResolvePointer(uint32_t token)
{
    return portRelocResolvePointerDebug(token, nullptr, 0);
}

void *portRelocResolvePointerDebug(uint32_t token, const char *file, int line)
{
    if (token == 0) {
        return nullptr;
    }
    uint32_t index = 0;
    if (!decodeToken(token, &index)) {
        /* Rate-limit: an APPEAR figatree binding pass can resolve the same
         * stale token thousands of times per frame (each joint stream re-
         * checks). spdlog flushes on error so unrate-limited logging stalls
         * the main thread. Cap to one log per 1024 misses; the message is
         * the same value anyway. */
        static uint32_t sStaleLogCount = 0;
        if ((sStaleLogCount++ & 0x3FF) == 0) {
            uint32_t tokenGen   = token >> TOKEN_GENERATION_SHIFT;
            uint32_t tokenIndex = token & TOKEN_INDEX_MASK;
            uint32_t slotGen    = (sSlots && tokenIndex < sNextIndex) ? sSlots[tokenIndex].gen : 0;
            if (file != nullptr) {
                spdlog::error("RelocPointerTable: invalid/stale token 0x{:08X} "
                              "(token_gen=0x{:03X} slot_gen=0x{:03X} index={} max={}, caller={}:{}, miss_count={})",
                              token, tokenGen, slotGen, tokenIndex, sNextIndex - 1, file, line, sStaleLogCount);
            } else {
                spdlog::error("RelocPointerTable: invalid/stale token 0x{:08X} "
                              "(token_gen=0x{:03X} slot_gen=0x{:03X} index={} max={}, miss_count={})",
                              token, tokenGen, slotGen, tokenIndex, sNextIndex - 1, sStaleLogCount);
            }
        }
        return nullptr;
    }
    return sSlots[index].ptr;
}

void *portRelocTryResolvePointer(uint32_t token)
{
    uint32_t index = 0;
    if (!decodeToken(token, &index)) {
        return nullptr;
    }
    return sSlots[index].ptr;
}

/**
 * Selectively invalidate slots whose pointer falls in [base, base+size).
 * Each invalidated slot has its ptr cleared and gen bumped; the slot
 * index is pushed onto the free list for reuse.
 *
 * Called from port_taskman_evict_arena_caches with the scene arena range
 * — tokens for arena-backed data become stale, tokens for intern-buffer
 * data (which persists across scenes) remain valid.
 */
void portRelocInvalidateRange(const void *base, size_t size)
{
    if (sSlots == nullptr || base == nullptr || size == 0) {
        return;
    }
    uintptr_t lo = reinterpret_cast<uintptr_t>(base);
    uintptr_t hi = lo + size;
    for (uint32_t i = 1; i < sNextIndex; ++i) {
        if (sSlots[i].gen == 0) continue;       /* already free */
        uintptr_t p = reinterpret_cast<uintptr_t>(sSlots[i].ptr);
        if (p >= lo && p < hi) {
            journal(JOURNAL_INVALIDATE, i, sNextIndex);
            sSlots[i].ptr = nullptr;
            sSlots[i].gen = bumpSlotGeneration(sSlots[i].gen);
            sFreeIndices.push_back(i);
        }
    }
}

/**
 * Legacy whole-table reset. Now a no-op for the common scene-reset path
 * because invalidation is range-based via portRelocInvalidateRange().
 * Kept as a public API for diagnostic or test paths that want a hard
 * reset (e.g. switching ROMs); when called, it clears all slots and
 * resets the free list.
 *
 * Existing callers in lbRelocInitSetup() and friends used to call this
 * on every scene init. With the per-slot model, that wholesale reset
 * is the source of the variant-1/2/3 crash family (it invalidated
 * tokens for files still loaded in the intern buffer). The fix is to
 * stop calling this from scene-init paths; the range-based invalidator
 * does the right thing for scene-arena recycling, and persistent
 * intern-buffer file tokens stay valid.
 */
void portRelocResetPointerTable(void)
{
    if (sJournalEnabled && !sJournal.empty()) {
        spdlog::error("RelocPointerTable: hard reset while rollback journaling; earlier snapshots are invalid");
        sJournalBase += sJournal.size();
        sJournal.clear();
    }
    if (sSlots != nullptr) {
        memset(sSlots, 0, sCapacity * sizeof(Slot));
    }
    sNextIndex = 1;
    sFreeIndices.clear();
}

void portRelocJournalSetEnabled(int enabled)
{
    sJournalEnabled = (enabled != 0);
    sJournalBase += sJournal.size();
    sJournal.clear();
}

size_t portRelocJournalMark(void)
{
    return sJournalBase + sJournal.size();
}

void portRelocJournalUndoTo(size_t mark)
{
    while (sJournalBase + sJournal.size() > mark && !sJournal.empty()) {
        const JournalEntry e = sJournal.back();
        sJournal.pop_back();
        sSlots[e.index] = e.old;
        switch (e.kind) {
            case JOURNAL_REGISTER_NEW:
                sNextIndex = e.oldNextIndex;
                break;
            case JOURNAL_REGISTER_REUSED:
                sFreeIndices.push_back(e.index);
                break;
            case JOURNAL_INVALIDATE:
                sFreeIndices.pop_back();
                break;
        }
    }
}

void portRelocJournalForgetBefore(size_t mark)
{
    if (mark <= sJournalBase) {
        return;
    }
    const size_t drop = std::min(mark - sJournalBase, sJournal.size());
    sJournal.erase(sJournal.begin(), sJournal.begin() + drop);
    sJournalBase += drop;
}

/* Resync (rollback.cpp): the table goes over whole, as data with pointers translated. The room is fixed on
 * every device (kResyncSlots entries, kResyncFree free-list entries) so the spans are the same everywhere. */
static constexpr uint32_t kResyncSlots = 512 * 1024;   /* 8 MB */
static constexpr size_t kResyncFree = 64 * 1024;

int portRelocResyncSpans(void **slots, size_t *slots_bytes, void **free_list, size_t *free_used, size_t *free_cap,
                         void **next_index, size_t *next_size)
{
    ensureCapacity();
    if (sSlots == nullptr || sCapacity > kResyncSlots || sFreeIndices.size() > kResyncFree) {
        return 0;
    }
    if (sCapacity < kResyncSlots) {   /* grow once to the fixed room (zero pages until used) */
        Slot *grown = (Slot *)SlotsGrow(sSlots, (size_t)sCapacity * sizeof(Slot), (size_t)kResyncSlots * sizeof(Slot));
        if (grown == nullptr) {
            return 0;
        }
        sSlots = grown;
        memset(sSlots + sCapacity, 0, (kResyncSlots - sCapacity) * sizeof(Slot));
        sCapacity = kResyncSlots;
    }
    sFreeIndices.reserve(kResyncFree);
    *slots = sSlots;
    *slots_bytes = (size_t)kResyncSlots * sizeof(Slot);
    *free_list = sFreeIndices.data();
    *free_used = sFreeIndices.size() * sizeof(uint32_t);
    *free_cap = kResyncFree * sizeof(uint32_t);
    *next_index = &sNextIndex;
    *next_size = sizeof(sNextIndex);
    return 1;
}

void portRelocResyncReserve(void)
{
    void *a, *b, *c;
    size_t x, y, z, w;
    (void)portRelocResyncSpans(&a, &x, &b, &y, &z, &c, &w);   /* grows the table to its fixed room */
}

/* the spans' rooms (resync state size before the table exists) */
size_t portRelocResyncBytes(void)
{
    return (size_t)kResyncSlots * sizeof(Slot) + kResyncFree * sizeof(uint32_t) + ((sizeof(sNextIndex) + 7) & ~(size_t)7);
}

/* Before a resync load: the free list's room is all usable (its contents come from the host); after it: its
 * length is the host's. The undo journal is from the old timeline. */
void portRelocResyncBeforeLoad(void)
{
    sFreeIndices.resize(kResyncFree);
}

void portRelocResyncAfterLoad(size_t free_used)
{
    sFreeIndices.resize(free_used / sizeof(uint32_t));
    sJournalBase += sJournal.size();
    sJournal.clear();
}

} /* extern "C" */

/* Re-entry (the game stopped inside a launcher, to be started again later):
 * free the token table and its undo journal. */
extern "C" void portRelocTableReleaseForReentry(void)
{
    SlotsFree(sSlots);
    sSlots = nullptr;
    sCapacity = 0;
    sNextIndex = 1;
    std::vector<JournalEntry>().swap(sJournal);
    sJournalBase = 0;
}
